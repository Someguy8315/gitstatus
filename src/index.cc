// Copyright 2019 Roman Perepelitsa.
//
// This file is part of GitStatus.
//
// GitStatus is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// GitStatus is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with GitStatus. If not, see <https://www.gnu.org/licenses/>.

#include "index.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iterator>
#include <mutex>
#include <stack>

#include "algorithm.h"
#include "check.h"
#include "dir.h"
#include "git.h"
#include "index.h"
#include "print.h"
#include "scope_guard.h"
#include "stat.h"
#include "string_cmp.h"
#include "thread_pool.h"

namespace gitstatus {

namespace {

void CommonDir(Str<> str, const char* a, const char* b, size_t* dir_len, size_t* dir_depth) {
  *dir_len = 0;
  *dir_depth = 0;
  for (size_t i = 1; str.Eq(*a, *b) && *a; ++i, ++a, ++b) {
    if (*a == '/') {
      *dir_len = i;
      ++*dir_depth;
    }
  }
}

size_t Weight(const IndexDir& dir) { return 1 + dir.subdirs.size() + dir.files.size(); }

bool MTimeEq(const git_index_time& index, const struct timespec& workdir) {
  if (index.seconds != workdir.tv_sec) return false;
  if (int64_t{index.nanoseconds} == workdir.tv_nsec) return true;
#ifdef GITSTATUS_ZERO_NSEC
  return index.nanoseconds == 0;
#else
  return false;
#endif
}

bool CheckWorktree(const git_index_entry* entry) {
  return !(entry->flags & GIT_INDEX_ENTRY_VALID) &&
         !(entry->flags_extended & GIT_INDEX_ENTRY_SKIP_WORKTREE);
}

bool IsModified(const git_index_entry* entry, const Stat& st, const RepoCaps& caps) {
  mode_t mode = st.st_mode;
  if (S_ISREG(mode)) {
    if (!caps.has_symlinks && S_ISLNK(entry->mode)) {
      mode = entry->mode;
    } else if (!caps.trust_filemode) {
      mode = entry->mode;
    } else {
      mode = S_IFREG | (mode & 0100 ? 0755 : 0644);
    }
  } else {
    mode &= S_IFMT;
  }

  bool res = false;

#define COND(field, cond...) \
  if (cond) {                \
  } else                     \
    res = true,              \
    LOG(DEBUG) << "Dirty candidate (modified): " << Print(entry->path) << ": " #field " "

  COND(ino, !entry->ino || entry->ino == static_cast<std::uint32_t>(st.st_ino))
      << entry->ino << " => " << static_cast<std::uint32_t>(st.st_ino);

  COND(stage, GIT_INDEX_ENTRY_STAGE(entry) == 0) << "=> " << GIT_INDEX_ENTRY_STAGE(entry);
  COND(fsize, int64_t{entry->file_size} == st.st_size) << entry->file_size << " => " << st.st_size;
  COND(mtime, MTimeEq(entry->mtime, MTim(st))) << Print(entry->mtime) << " => " << Print(MTim(st));
  COND(mode, entry->mode == mode) << std::oct << entry->mode << " => " << std::oct << mode;

#undef COND

  return res;
}

#ifdef _WIN32
using ScanRoot = const std::wstring&;
#else
using ScanRoot = int;
#endif

bool IsDotGitEntry(const Str<>& str, const IndexDir& dir, StringView basename) {
  return str.Eq(basename, StringView(".git/")) ||
         (dir.path.len == 0 && str.Eq(basename, StringView(".git")));
}

DirFingerprint ComputeDirFingerprint(const IndexDir& dir) {
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;
  auto MixBytes = [&](const void* data, size_t len) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i != len; ++i) {
      h1 = (h1 ^ p[i]) * 1099511628211ULL;
      h2 = (h2 ^ (static_cast<uint64_t>(p[i]) + 0x9e3779b97f4a7c15ULL + (h2 << 6) + (h2 >> 2)));
    }
    h1 ^= 0xffULL;
    h2 = (h2 ^ (len + 1)) * 0xbf58476d1ce4e5b9ULL;
  };
  auto MixVal = [&](auto v) { MixBytes(&v, sizeof(v)); };

  for (const StringView& s : dir.subdirs) {
    MixBytes(s.ptr, s.len);
  }
  for (const git_index_entry* e : dir.files) {
    MixBytes(e->path, std::strlen(e->path));
    MixVal(e->mode);
    MixVal(e->file_size);
    MixVal(e->mtime.seconds);
    MixVal(e->mtime.nanoseconds);
    MixVal(e->ino);
    MixVal(e->flags);
    MixVal(e->flags_extended);
    MixBytes(e->id.id, sizeof(e->id.id));
  }
  return {h1, h2, dir.files.size(), dir.subdirs.size()};
}

bool IsStatCandidate(ScanRoot root, const git_index_entry* entry, const Stat& st,
                     const ScanOpts& opts, std::vector<StatCandidate>& stat_candidates) {
  // An existing gitlink directory without .git is uninitialized. Probe on every query:
  // initializing a submodule need not change its parent directory's listing.
  if (entry->mode == GIT_FILEMODE_COMMIT && S_ISDIR(st.st_mode)) {
    if (opts.skip_gitlinks) return false;
#ifdef _WIN32
    std::wstring path = root;
    AppendWidePath(path, StringView(entry->path));
    path += L"\\.git";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetLastError() != ERROR_FILE_NOT_FOUND;
#else
    struct stat marker;
    return !fstatat(root, (std::string(entry->path) + "/.git").c_str(), &marker,
                    AT_SYMLINK_NOFOLLOW) ||
           errno != ENOENT;
#endif
  }
  if (!S_ISREG(st.st_mode) || GIT_INDEX_ENTRY_STAGE(entry)) return true;
  if (opts.verified) {
    auto it = opts.verified->find(entry->path);
    if (it != opts.verified->end() && StatEq(it->second.st, st) &&
        git_oid_equal(&it->second.id, &entry->id) && it->second.mode == entry->mode) {
      return false;
    }
  }
  stat_candidates.push_back({entry, st});
  return true;
}

#ifdef _WIN32

// Unlike the POSIX version below, this lists every directory even without include_untracked:
// a listing carries the metadata of all its files, which is cheaper than querying each file.
// For the same reason it has no use for the untracked cache, which only saves the listing.
// Instead, it lists only the directories marked as changed and reuses the last listing of others.
std::vector<const char*> ScanDirs(git_index* index, const std::wstring& root,
                                  IndexDir* const* begin, IndexDir* const* end,
                                  const RepoCaps& caps, const ScanOpts& opts,
                                  std::vector<StatCandidate>& stat_candidates) {
  const Str<> str(caps.case_sensitive);

  Arena arena;
  std::vector<const char*> dirty_candidates;
  std::vector<char*> entries;
  entries.reserve(128);
  std::wstring dir_path;

  auto List = [&](IndexDir& dir) {
    dir.arena.Reuse();
    dir.candidates.clear();
    dir.unmatched.clear();
    dir.modified.clear();

    auto AddCandidate = [&](const char* kind, const char* path) {
      LOG(DEBUG) << "Dirty candidate (" << kind << "): " << Print(path);
      dir.candidates.push_back(path);
    };

    auto Deleted = [&](const git_index_entry* file) {
      if (CheckWorktree(file)) AddCandidate("deleted", file->path);
    };

    auto Basename = [&](const git_index_entry* e) { return e->path + dir.path.len; };

    entries.clear();
    arena.Reuse();
    dir_path = root;
    AppendWidePath(dir_path, dir.path);
    if (!(dir.listed = ListDir(dir_path, arena, entries, caps.case_sensitive, &dir.id))) {
      // Subdirectories have their own scans. A directory pathspec would diff them again.
      for (const auto* file : dir.files) Deleted(file);
      return;
    }

    const git_index_entry* const* file = dir.files.data();
    const git_index_entry* const* file_end = file + dir.files.size();
    const StringView* subdir = dir.subdirs.data();
    const StringView* subdir_end = subdir + dir.subdirs.size();

    for (char* entry : entries) {
      bool matched = false;

      for (; file != file_end; ++file) {
        int cmp = str.Cmp(Basename(*file), entry);
        if (cmp < 0) {
          Deleted(*file);
        } else if (cmp == 0) {
          if (CheckWorktree(*file) && IsModified(*file, EntryStat(entry), caps)) {
            dir.modified.push_back({*file, EntryStat(entry)});
          }
          matched = true;
          ++file;
          break;
        } else {
          break;
        }
      }

      if (matched) continue;

      for (; subdir != subdir_end; ++subdir) {
        int cmp = str.Cmp(*subdir, entry);
        if (cmp > 0) break;
        if (cmp == 0) {
          matched = true;
          ++subdir;
          break;
        }
      }

      if (!matched) {
        StringView basename(entry);
        if (entry[-1] == DT_DIR) entry[basename.len++] = '/';
        if (!IsDotGitEntry(str, dir, basename)) {
          const char* path = dir.arena.StrCat(dir.path, basename);
          LOG(DEBUG) << "Dirty candidate (new): " << Print(path);
          dir.unmatched.push_back(path);
        }
      }
    }

    for (; file != file_end; ++file) Deleted(*file);
    dir.changed = false;
  };

  for (IndexDir* const* it = begin; it != end; ++it) {
    IndexDir& dir = **it;
    if (dir.changed || !dir.listed) List(dir);
    dirty_candidates.insert(dirty_candidates.end(), dir.candidates.begin(), dir.candidates.end());
    if (opts.include_untracked) {
      dirty_candidates.insert(dirty_candidates.end(), dir.unmatched.begin(), dir.unmatched.end());
    }
    for (const StatCandidate& m : dir.modified) {
      if (IsStatCandidate(root, m.entry, m.st, opts, stat_candidates)) {
        LOG(DEBUG) << "Dirty candidate (modified): " << Print(m.entry->path);
        dirty_candidates.push_back(m.entry->path);
      }
    }
  }

  return dirty_candidates;
}

#else  // _WIN32

int OpenDir(int parent_fd, const char* name) {
  return openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

void OpenTail(int* fds, size_t nfds, int root_fd, StringView dirname, Arena& arena) {
  CHECK(fds && nfds && root_fd >= 0);
  std::fill(fds, fds + nfds, -1);
  if (!dirname.len) return;
  CHECK(dirname.len > 1);
  CHECK(dirname.ptr[0] != '/');
  CHECK(dirname.ptr[dirname.len - 1] == '/');

  char* begin = arena.StrDup(dirname.ptr, dirname.len - 1);
  WithArena<std::vector<const char*>> subdirs(&arena);
  subdirs.reserve(nfds + 1);

  for (char* sep = begin + dirname.len - 1; subdirs.size() < nfds;) {
    sep = FindLast(begin, sep, '/');
    if (sep == begin) break;
    *sep = 0;
    subdirs.push_back(sep + 1);
  }
  subdirs.push_back(begin);
  if (subdirs.size() < nfds + 1) subdirs.push_back(".");
  CHECK(subdirs.size() <= nfds + 1);

  for (size_t i = subdirs.size(); i != 1; --i) {
    const char* path = subdirs[i - 1];
    if ((root_fd = OpenDir(root_fd, path)) < 0) {
      for (; i != subdirs.size(); ++i) {
        CHECK(!close(fds[i - 1])) << Errno();
        fds[i - 1] = -1;
      }
      return;
    }
    fds[i - 2] = root_fd;
  }
}

std::vector<const char*> ScanDirs(git_index* index, int root_fd, IndexDir* const* begin,
                                  IndexDir* const* end, const RepoCaps& caps,
                                  const ScanOpts& opts,
                                  std::vector<StatCandidate>& stat_candidates) {
  const Str<> str(caps.case_sensitive);

  Arena arena;
  std::vector<const char*> dirty_candidates;
  std::vector<char*> entries;
  entries.reserve(128);

  auto AddCandidate = [&](const char* kind, const char* path) {
    if (kind) LOG(DEBUG) << "Dirty candidate (" << kind << "): " << Print(path);
    dirty_candidates.push_back(path);
  };

  constexpr ssize_t kDirStackSize = 5;
  int dir_fd[kDirStackSize];
  std::fill(std::begin(dir_fd), std::end(dir_fd), -1);
  auto Close = [](int& fd) {
    if (fd >= 0) {
      CHECK(!close(fd)) << Errno();
      fd = -1;
    }
  };
  auto CloseAll = [&] { std::for_each(std::begin(dir_fd), std::end(dir_fd), Close); };
  ON_SCOPE_EXIT(&) { CloseAll(); };
  if (begin != end) OpenTail(dir_fd, kDirStackSize, root_fd, (*begin)->path, arena);

  for (IndexDir* const* it = begin; it != end; ++it) {
    IndexDir& dir = **it;

    auto Basename = [&](const git_index_entry* e) { return e->path + dir.path.len; };

    auto Deleted = [&](const git_index_entry* file) {
      if (CheckWorktree(file)) AddCandidate("deleted", file->path);
    };

    auto Unreadable = [&]() {
      dir.st = {};
      dir.unmatched.clear();
      dir.arena.Reuse();
      for (const auto* file : dir.files) Deleted(file);
    };

    auto StatFile = [&](const git_index_entry* file, const char* name) {
      if (!CheckWorktree(file)) return;
      struct stat st;
      if (fstatat(*dir_fd, name, &st, AT_SYMLINK_NOFOLLOW)) {
        AddCandidate(errno == ENOENT ? "deleted" : "unreadable", file->path);
      } else if (IsModified(file, st, caps) &&
                 IsStatCandidate(root_fd, file, st, opts, stat_candidates)) {
        AddCandidate(nullptr, file->path);
      }
    };

    ssize_t d = 0;
    if ((it == begin || (d = it[-1]->depth + 1 - dir.depth) < kDirStackSize) && dir_fd[d] >= 0) {
      CHECK(d >= 0);
      int fd = OpenDir(dir_fd[d], arena.StrDup(dir.basename.ptr, dir.basename.len));
      for (ssize_t i = 0; i != d; ++i) Close(dir_fd[i]);
      std::rotate(dir_fd, dir_fd + (d ? d : kDirStackSize) - 1, dir_fd + kDirStackSize);
      Close(*dir_fd);
      *dir_fd = fd;
    } else {
      CloseAll();
      if (dir.path.len) {
        CHECK(dir.path.ptr[0] != '/');
        CHECK(dir.path.ptr[dir.path.len - 1] == '/');
        *dir_fd = OpenDir(root_fd, arena.StrDup(dir.path.ptr, dir.path.len - 1));
      } else {
        VERIFY((*dir_fd = dup(root_fd)) >= 0) << Errno();
      }
    }
    if (*dir_fd < 0) {
      CloseAll();
      Unreadable();
      continue;
    }

    if (!opts.include_untracked) {
      for (const auto* file : dir.files) StatFile(file, Basename(file));
      continue;
    }

    if (opts.untracked_cache != Tribool::kFalse) {
      struct stat st;
      if (fstat(*dir_fd, &st)) {
        Unreadable();
        continue;
      }
      if (opts.untracked_cache == Tribool::kTrue && StatEq(st, dir.st)) {
        for (const auto* file : dir.files) StatFile(file, Basename(file));
        for (const char* path : dir.unmatched) AddCandidate("new", path);
        continue;
      }
      dir.st = st;
    }

    entries.clear();
    arena.Reuse();
    if (!ListDir(*dir_fd, arena, entries, caps.precompose_unicode, caps.case_sensitive)) {
      Unreadable();
      continue;
    }
    dir.unmatched.clear();
    dir.arena.Reuse();

    const git_index_entry* const* file = dir.files.data();
    const git_index_entry* const* file_end = file + dir.files.size();
    const StringView* subdir = dir.subdirs.data();
    const StringView* subdir_end = subdir + dir.subdirs.size();

    for (char* entry : entries) {
      bool matched = false;

      for (; file != file_end; ++file) {
        int cmp = str.Cmp(Basename(*file), entry);
        if (cmp < 0) {
          Deleted(*file);
        } else if (cmp == 0) {
          StatFile(*file, entry);
          matched = true;
          ++file;
          break;
        } else {
          break;
        }
      }

      if (matched) continue;

      for (; subdir != subdir_end; ++subdir) {
        int cmp = str.Cmp(*subdir, entry);
        if (cmp > 0) break;
        if (cmp == 0) {
          matched = true;
          ++subdir;
          break;
        }
      }

      if (!matched) {
        StringView basename(entry);
        if (entry[-1] == DT_DIR) entry[basename.len++] = '/';
        if (IsDotGitEntry(str, dir, basename)) continue;
        char* path = dir.arena.StrCat(dir.path, basename);
        dir.unmatched.push_back(path);
        AddCandidate("new", path);
      }
    }

    for (; file != file_end; ++file) Deleted(*file);
  }

  return dirty_candidates;
}

bool NeedsFsmScan(const IndexDir& dir, bool include_untracked) {
  return !dir.fsm_cached || dir.fsm_changed || (include_untracked && !dir.fsm_untracked_valid);
}

void ScanDirFsm(int dir_fd, IndexDir& dir, const RepoCaps& caps, bool include_untracked,
                Arena& scratch, std::vector<char*>& entries) {
  const Str<> str(caps.case_sensitive);
  auto Basename = [&](const git_index_entry* e) { return e->path + dir.path.len; };

  dir.fsm_candidates.clear();
  dir.fsm_modified.clear();
  // Invalidate mtime untracked cache so any later fallback to non-fsmonitor mode re-lists.
  dir.st = {};

  auto Deleted = [&](const git_index_entry* file) {
    if (CheckWorktree(file)) dir.fsm_candidates.push_back(file->path);
  };

  if (dir_fd < 0) {
    dir.unmatched.clear();
    dir.arena.Reuse();
    for (const auto* file : dir.files) Deleted(file);
    dir.fsm_cached = true;
    dir.fsm_changed = false;
    dir.fsm_untracked_valid = include_untracked;
    return;
  }

  auto StatFile = [&](const git_index_entry* file, const char* name) {
    if (!CheckWorktree(file)) return;
    struct stat st;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW)) {
      dir.fsm_candidates.push_back(file->path);
    } else if (IsModified(file, st, caps)) {
      dir.fsm_modified.push_back({file, st});
    }
  };

  if (!include_untracked) {
    for (const auto* file : dir.files) StatFile(file, Basename(file));
    dir.fsm_cached = true;
    dir.fsm_changed = false;
    dir.fsm_untracked_valid = false;
    return;
  }

  entries.clear();
  scratch.Reuse();
  if (!ListDir(dir_fd, scratch, entries, caps.precompose_unicode, caps.case_sensitive)) {
    dir.unmatched.clear();
    dir.arena.Reuse();
    for (const auto* file : dir.files) Deleted(file);
    dir.fsm_cached = true;
    dir.fsm_changed = false;
    dir.fsm_untracked_valid = true;
    return;
  }

  dir.unmatched.clear();
  dir.arena.Reuse();

  const git_index_entry* const* file = dir.files.data();
  const git_index_entry* const* file_end = file + dir.files.size();
  const StringView* subdir = dir.subdirs.data();
  const StringView* subdir_end = subdir + dir.subdirs.size();

  for (char* entry : entries) {
    bool matched = false;
    for (; file != file_end; ++file) {
      int cmp = str.Cmp(Basename(*file), entry);
      if (cmp < 0) {
        Deleted(*file);
      } else if (cmp == 0) {
        StatFile(*file, entry);
        matched = true;
        ++file;
        break;
      } else {
        break;
      }
    }
    if (matched) continue;
    for (; subdir != subdir_end; ++subdir) {
      int cmp = str.Cmp(*subdir, entry);
      if (cmp > 0) break;
      if (cmp == 0) {
        matched = true;
        ++subdir;
        break;
      }
    }
    if (!matched) {
      StringView basename(entry);
      if (entry[-1] == DT_DIR) entry[basename.len++] = '/';
      if (IsDotGitEntry(str, dir, basename)) continue;
      dir.unmatched.push_back(dir.arena.StrCat(dir.path, basename));
    }
  }
  for (; file != file_end; ++file) Deleted(*file);

  dir.fsm_cached = true;
  dir.fsm_changed = false;
  dir.fsm_untracked_valid = true;
}

void EmitCachedFsm(int root_fd, const IndexDir& dir, const ScanOpts& opts,
                   std::vector<const char*>& out, std::vector<StatCandidate>& stat_candidates) {
  out.insert(out.end(), dir.fsm_candidates.begin(), dir.fsm_candidates.end());
  if (opts.include_untracked) {
    out.insert(out.end(), dir.unmatched.begin(), dir.unmatched.end());
  }
  for (const StatCandidate& m : dir.fsm_modified) {
    if (IsStatCandidate(root_fd, m.entry, m.st, opts, stat_candidates)) {
      out.push_back(m.entry->path);
    }
  }
}

std::vector<const char*> ScanDirsFsm(int root_fd, IndexDir* const* begin, IndexDir* const* end,
                                     const RepoCaps& caps, const ScanOpts& opts,
                                     std::vector<StatCandidate>& stat_candidates) {
  Arena arena;
  std::vector<const char*> dirty_candidates;
  std::vector<char*> entries;
  entries.reserve(128);

  constexpr ssize_t kDirStackSize = 5;
  int dir_fd[kDirStackSize];
  std::fill(std::begin(dir_fd), std::end(dir_fd), -1);
  auto Close = [](int& fd) {
    if (fd >= 0) {
      CHECK(!close(fd)) << Errno();
      fd = -1;
    }
  };
  auto CloseAll = [&] { std::for_each(std::begin(dir_fd), std::end(dir_fd), Close); };
  ON_SCOPE_EXIT(&) { CloseAll(); };

  IndexDir* const* prev_opened = nullptr;
  for (IndexDir* const* it = begin; it != end; ++it) {
    IndexDir& dir = **it;
    if (NeedsFsmScan(dir, opts.include_untracked)) {
      ssize_t d = 0;
      if (prev_opened && prev_opened + 1 == it &&
          (d = (*prev_opened)->depth + 1 - dir.depth) < kDirStackSize && dir_fd[d] >= 0) {
        CHECK(d >= 0);
        int fd = OpenDir(dir_fd[d], arena.StrDup(dir.basename.ptr, dir.basename.len));
        for (ssize_t i = 0; i != d; ++i) Close(dir_fd[i]);
        std::rotate(dir_fd, dir_fd + (d ? d : kDirStackSize) - 1, dir_fd + kDirStackSize);
        Close(*dir_fd);
        *dir_fd = fd;
      } else {
        CloseAll();
        if (dir.path.len) {
          CHECK(dir.path.ptr[0] != '/');
          CHECK(dir.path.ptr[dir.path.len - 1] == '/');
          *dir_fd = OpenDir(root_fd, arena.StrDup(dir.path.ptr, dir.path.len - 1));
        } else {
          VERIFY((*dir_fd = dup(root_fd)) >= 0) << Errno();
        }
      }
      prev_opened = it;
      ScanDirFsm(*dir_fd, dir, caps, opts.include_untracked, arena, entries);
    }
    EmitCachedFsm(root_fd, dir, opts, dirty_candidates, stat_candidates);
  }

  return dirty_candidates;
}

#endif  // _WIN32

}  // namespace

RepoCaps::RepoCaps(git_repository* repo, git_index* index) {
  const int caps = git_index_caps(index);
  trust_filemode = !(caps & GIT_INDEX_CAPABILITY_NO_FILEMODE);
  has_symlinks = !(caps & GIT_INDEX_CAPABILITY_NO_SYMLINKS);
  case_sensitive = IsCaseSensitive(index);
  git_config* cfg;
  VERIFY(!git_repository_config_snapshot(&cfg, repo)) << GitError();
  ON_SCOPE_EXIT(=) { git_config_free(cfg); };
  int precompose = 0;
  int error = git_config_get_bool(&precompose, cfg, "core.precomposeunicode");
  VERIFY(!error || error == GIT_ENOTFOUND) << GitError();
  precompose_unicode = precompose != 0;
  LOG(DEBUG) << "Repository capabilities for " << Print(git_repository_workdir(repo)) << ": "
             << "is_filemode_trustworthy = " << std::boolalpha << trust_filemode << ", "
             << "index_supports_symlinks = " << std::boolalpha << has_symlinks << ", "
             << "index_is_case_sensitive = " << std::boolalpha << case_sensitive << ", "
             << "precompose_unicode = " << std::boolalpha << precompose_unicode;
}

Index::Index(git_repository* repo, git_index* index, std::unique_ptr<Index> prev)
    : dirs_(&arena_),
      splits_(&arena_),
      git_index_(index),
      root_dir_(git_repository_workdir(repo)),
      caps_(repo, index) {
#ifndef _WIN32
  const char* gitdir = git_repository_path(repo);
  if (gitdir && *gitdir) fsm_ipc_path_ = std::string(gitdir) + "fsmonitor--daemon.ipc";
#endif
  size_t total_weight = InitDirs(index);
  InitSplits(total_weight);
  if (prev) ReuseFrom(std::move(prev));
}

Index::~Index() {
  // The arena frees the directories without destroying them, but they own memory outside of it.
  for (IndexDir* dir : dirs_) dir->~IndexDir();
}

size_t Index::InitDirs(git_index* index) {
  const Str<> str(IsCaseSensitive(index));
  const size_t index_size = git_index_entrycount(index);
  dirs_.reserve(index_size / 8);
  std::stack<IndexDir*> stack;
  stack.push(arena_.DirectInit<IndexDir>(&arena_));

  size_t total_weight = 0;
  auto PopDir = [&] {
    CHECK(!stack.empty());
    IndexDir* top = stack.top();
    CHECK(top->depth + 1 == stack.size());
    if (!std::is_sorted(top->subdirs.begin(), top->subdirs.end(), str.Lt)) {
      StrSort(top->subdirs.begin(), top->subdirs.end(), str.case_sensitive);
    }
    top->fingerprint = ComputeDirFingerprint(*top);
    total_weight += Weight(*top);
    dirs_.push_back(top);
    stack.pop();
  };

  for (size_t i = 0; i != index_size; ++i) {
    const git_index_entry* entry = git_index_get_byindex_no_sort(index, i);
    IndexDir* prev = stack.top();
    size_t common_len, common_depth;
    CommonDir(str, prev->path.ptr, entry->path, &common_len, &common_depth);
    CHECK(common_depth <= prev->depth);

    for (size_t i = common_depth; i != prev->depth; ++i) PopDir();

    for (const char* p = entry->path + common_len; (p = std::strchr(p, '/')); ++p) {
      IndexDir* top = stack.top();
      size_t path_len = static_cast<size_t>(p - entry->path + 1);
      // Copy directory paths into arena_ so they remain valid if git_index_ is reloaded.
      char* path_copy = arena_.StrDup(entry->path, path_len);
      StringView subdir(path_copy + top->path.len, path_len - top->path.len - 1);
      top->subdirs.push_back(subdir);
      IndexDir* dir = arena_.DirectInit<IndexDir>(&arena_);
      dir->path = StringView(path_copy, path_len);
      dir->basename = subdir;
      dir->depth = stack.size();
      CHECK(dir->path.ptr[dir->path.len - 1] == '/');
      stack.push(dir);
    }

    CHECK(!stack.empty());
    IndexDir* dir = stack.top();
    dir->files.push_back(entry);
  }

  CHECK(!stack.empty());
  do {
    PopDir();
  } while (!stack.empty());
  std::reverse(dirs_.begin(), dirs_.end());

  return total_weight;
}

void Index::ReuseFrom(std::unique_ptr<Index> prev) {
  if (!prev || !(caps_ == prev->caps_)) return;
#ifdef _WIN32
  if (prev->dirs_by_id_.empty()) return;
  std::unordered_map<std::string, IndexDir*> prev_dirs;
  prev_dirs.reserve(prev->dirs_.size());
  for (IndexDir* d : prev->dirs_) {
    prev_dirs.emplace(std::string(d->path.ptr, d->path.len), d);
  }
  journal_ = std::move(prev->journal_);
  dirs_by_id_.reserve(dirs_.size());
  size_t reused = 0;
  for (IndexDir* dir : dirs_) {
    auto it = prev_dirs.find(std::string(dir->path.ptr, dir->path.len));
    if (it == prev_dirs.end()) continue;
    IndexDir* old = it->second;
    if (!old->listed) continue;
    // Keep the previous NTFS file ID in dirs_by_id_ even when this directory will be re-listed,
    // so MarkChangedDirs() still observes a directory rename/move affecting its subtree.
    dir->id = old->id;
    dir->listed = true;
    dirs_by_id_.emplace(dir->id.file, dir);
    if (!old->changed && old->candidates.empty() && old->modified.empty() &&
        dir->fingerprint == old->fingerprint) {
      dir->changed = false;
      dir->arena = std::move(old->arena);
      dir->unmatched = std::move(old->unmatched);
      ++reused;
    } else {
      dir->changed = true;
    }
  }
  LOG(INFO) << "Reused " << reused << " of " << dirs_.size()
            << " cached directory listings across index reload";
#else
  if (!prev->fsm_active_ || fsm_ipc_path_ != prev->fsm_ipc_path_) return;
  std::unordered_map<std::string, IndexDir*> prev_dirs;
  prev_dirs.reserve(prev->dirs_.size());
  for (IndexDir* d : prev->dirs_) {
    prev_dirs.emplace(std::string(d->path.ptr, d->path.len), d);
  }
  fsmonitor_ = std::move(prev->fsmonitor_);
  fsm_active_ = true;
  size_t reused = 0;
  for (IndexDir* dir : dirs_) {
    auto it = prev_dirs.find(std::string(dir->path.ptr, dir->path.len));
    if (it == prev_dirs.end()) continue;
    IndexDir* old = it->second;
    if (old->fsm_cached && !old->fsm_changed && old->fsm_candidates.empty() &&
        old->fsm_modified.empty() && dir->fingerprint == old->fingerprint) {
      dir->fsm_cached = true;
      dir->fsm_changed = false;
      dir->fsm_untracked_valid = old->fsm_untracked_valid;
      dir->arena = std::move(old->arena);
      dir->unmatched = std::move(old->unmatched);
      ++reused;
    }
  }
  LOG(INFO) << "fsmonitor: reused " << reused << " of " << dirs_.size()
            << " cached directories across index reload";
#endif
}

void Index::InitSplits(size_t total_weight) {
#ifdef _WIN32
  // Listing a directory costs around 100us of CPU on Windows, so small batches spread it better.
  constexpr size_t kMinShardWeight = 64;
#else
  constexpr size_t kMinShardWeight = 512;
#endif
  const size_t kNumShards = 16 * GlobalThreadPool()->num_threads();
  const size_t shard_weight =
      std::max(kMinShardWeight, (total_weight + kNumShards - 1) / kNumShards);

  splits_.reserve(kNumShards + 1);
  splits_.push_back(0);

  for (size_t i = 0, w = 0; i != dirs_.size(); ++i) {
    w += Weight(*dirs_[i]);
    if (w >= shard_weight) {
      w = 0;
      splits_.push_back(i + 1);
    }
  }

  if (splits_.back() != dirs_.size()) splits_.push_back(dirs_.size());
  CHECK(splits_.size() <= kNumShards + 1);
  CHECK(std::is_sorted(splits_.begin(), splits_.end()));
  CHECK(std::adjacent_find(splits_.begin(), splits_.end()) == splits_.end());
}

#ifdef _WIN32

void Index::MarkChangedDirs(const std::wstring& root) {
  bool all = false;

  auto Mark = [&](uint64_t id) {
    auto range = dirs_by_id_.equal_range(id);
    for (auto it = range.first; it != range.second; ++it) it->second->changed = true;
    return range.first != range.second;
  };

  // Every change is reported with the ID of the directory it was made in.
  if (!journal_.ReadChanges(root, [&](uint64_t file, uint64_t parent, bool moved) {
        Mark(parent);
        // Rather than find out which subdirectories moved along with a directory, list everything.
        if (Mark(file) && moved) all = true;
      })) {
    all = true;
  }

  for (IndexDir* dir : dirs_) {
    // Directories behind junctions to other volumes are not in the journal.
    if (all || dir->id.volume != journal_.volume()) dir->changed = true;
  }
}

#else  // _WIN32

std::string Index::NormalizePathKey(StringView path) const {
  std::string key(path.ptr, path.len);
  if (!caps_.case_sensitive) {
    for (char& c : key) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return key;
}

void Index::InitDirsByPath() {
  if (!dirs_by_path_.empty()) return;
  dirs_by_path_.reserve(dirs_.size());
  for (size_t i = 0; i != dirs_.size(); ++i) {
    dirs_by_path_.emplace(NormalizePathKey(dirs_[i]->path), i);
  }
}

void Index::MarkChangedPath(StringView path) {
  size_t len = path.len;
  while (len > 0 && path.ptr[len - 1] == '/') --len;
  if (len == 0) {
    for (IndexDir* dir : dirs_) {
      dir->fsm_changed = true;
      dir->fsm_untracked_valid = false;
    }
    return;
  }

  std::string key = NormalizePathKey(StringView(path.ptr, len));

  // If `path` is itself a tracked directory (e.g. renamed or deleted), mark it and its whole
  // subtree, which occupies a contiguous pre-order DFS slice in `dirs_`.
  key.push_back('/');
  auto dit = dirs_by_path_.find(key);
  if (dit != dirs_by_path_.end()) {
    size_t idx = dit->second;
    size_t base_depth = dirs_[idx]->depth;
    dirs_[idx]->fsm_changed = true;
    dirs_[idx]->fsm_untracked_valid = false;
    for (size_t j = idx + 1; j < dirs_.size() && dirs_[j]->depth > base_depth; ++j) {
      dirs_[j]->fsm_changed = true;
      dirs_[j]->fsm_untracked_valid = false;
    }
  }
  key.pop_back();

  // Walk up ancestor directories until we hit the nearest tracked directory (always exists at "").
  while (true) {
    size_t slash = key.rfind('/');
    if (slash == std::string::npos) {
      auto rit = dirs_by_path_.find("");
      if (rit != dirs_by_path_.end()) {
        dirs_[rit->second]->fsm_changed = true;
        dirs_[rit->second]->fsm_untracked_valid = false;
      }
      return;
    }
    key.resize(slash + 1);
    auto pit = dirs_by_path_.find(key);
    if (pit != dirs_by_path_.end()) {
      dirs_[pit->second]->fsm_changed = true;
      dirs_[pit->second]->fsm_untracked_valid = false;
      return;
    }
    key.pop_back();
  }
}

void Index::InvalidateFsm() {
  fsmonitor_.Reset();
  if (!fsm_active_) return;
  fsm_active_ = false;
  for (IndexDir* dir : dirs_) {
    dir->fsm_cached = false;
    dir->fsm_changed = true;
    dir->fsm_untracked_valid = false;
    dir->fsm_candidates.clear();
    dir->fsm_modified.clear();
  }
}

bool Index::MarkChangedDirsFsm() {
  if (fsm_ipc_path_.empty()) return false;
  InitDirsByPath();
  bool trivial = true;
  if (!fsmonitor_.ReadChanges(fsm_ipc_path_, trivial,
                              [&](StringView path) { MarkChangedPath(path); })) {
    InvalidateFsm();
    return false;
  }
  if (trivial || !fsm_active_) {
    for (IndexDir* dir : dirs_) {
      dir->fsm_changed = true;
      dir->fsm_untracked_valid = false;
    }
  }
  fsm_active_ = true;
  return true;
}

#endif  // _WIN32

std::vector<const char*> Index::GetDirtyCandidates(const ScanOpts& opts,
                                                   std::vector<StatCandidate>& stat_candidates) {
#ifdef _WIN32
  const std::wstring root = WidePath(root_dir_);
  MarkChangedDirs(root);
  struct OldDirId {
    IndexDir* dir;
    bool listed;
    uint64_t file;
  };
  std::vector<OldDirId> to_relist;
  for (IndexDir* dir : dirs_) {
    if (dir->changed || !dir->listed) to_relist.push_back({dir, dir->listed, dir->id.file});
  }
  const size_t relist = to_relist.size();
  LOG(INFO) << "Listing " << relist << " of " << dirs_.size() << " directories";
#else
  int root = open(root_dir_, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  VERIFY(root >= 0);
  ON_SCOPE_EXIT(&) { CHECK(!close(root)) << Errno(); };

  bool use_fsm = false;
  size_t relist = 0;
  if (opts.use_fsmonitor) {
    use_fsm = MarkChangedDirsFsm();
    if (use_fsm) {
      for (IndexDir* dir : dirs_) {
        if (NeedsFsmScan(*dir, opts.include_untracked)) ++relist;
      }
      LOG(INFO) << "fsmonitor: scanning " << relist << " of " << dirs_.size() << " directories";
    }
  } else if (fsm_active_) {
    InvalidateFsm();
  }
#endif

  CHECK(!splits_.empty());

  bool error = false;
  std::vector<const char*> res;

#ifdef _WIN32
  if (relist <= 1) {
    try {
      res = ScanDirs(git_index_, root, dirs_.data(), dirs_.data() + dirs_.size(), caps_, opts,
                     stat_candidates);
    } catch (const Exception&) {
      error = true;
    }
  } else
#else
  if (use_fsm && relist == 0) {
    for (IndexDir* dir : dirs_) {
      EmitCachedFsm(root, *dir, opts, res, stat_candidates);
    }
  } else if (use_fsm && relist <= 64) {
    try {
      Arena scratch;
      std::vector<char*> entries;
      entries.reserve(128);
      for (IndexDir* dir : dirs_) {
        if (NeedsFsmScan(*dir, opts.include_untracked)) {
          if (dir->path.len == 0) {
            ScanDirFsm(root, *dir, caps_, opts.include_untracked, scratch, entries);
          } else {
            scratch.Reuse();
            int fd = OpenDir(root, scratch.StrDup(dir->path.ptr, dir->path.len - 1));
            ScanDirFsm(fd, *dir, caps_, opts.include_untracked, scratch, entries);
            if (fd >= 0) CHECK(!close(fd)) << Errno();
          }
        }
        EmitCachedFsm(root, *dir, opts, res, stat_candidates);
      }
    } catch (const Exception&) {
      error = true;
    }
  } else
#endif
  {
    std::mutex mutex;
    std::condition_variable cv;
    size_t inflight = splits_.size() - 1;

    for (size_t i = 0; i != splits_.size() - 1; ++i) {
      size_t from = splits_[i];
      size_t to = splits_[i + 1];

      GlobalThreadPool()->Schedule([&, from, to]() {
        ON_SCOPE_EXIT(&) {
          std::unique_lock<std::mutex> lock(mutex);
          CHECK(inflight);
          if (--inflight == 0) cv.notify_one();
        };
        try {
          std::vector<StatCandidate> stats;
#ifdef _WIN32
          std::vector<const char*> candidates = ScanDirs(
              git_index_, root, dirs_.data() + from, dirs_.data() + to, caps_, opts, stats);
#else
          std::vector<const char*> candidates =
              use_fsm ? ScanDirsFsm(root, dirs_.data() + from, dirs_.data() + to, caps_, opts, stats)
                      : ScanDirs(git_index_, root, dirs_.data() + from, dirs_.data() + to, caps_,
                                 opts, stats);
#endif
          if (!candidates.empty()) {
            std::unique_lock<std::mutex> lock(mutex);
            res.insert(res.end(), candidates.begin(), candidates.end());
            stat_candidates.insert(stat_candidates.end(), stats.begin(), stats.end());
          }
        } catch (const Exception&) {
          std::unique_lock<std::mutex> lock(mutex);
          error = true;
        }
      });
    }

    {
      std::unique_lock<std::mutex> lock(mutex);
      while (inflight) cv.wait(lock);
    }
  }

#ifdef _WIN32
  // Directories missing from dirs_by_id_ would miss their changes.
  if (error) {
    for (IndexDir* dir : dirs_) dir->changed = true;
  }
#else
  if (error && use_fsm) InvalidateFsm();
#endif
  VERIFY(!error);
#ifdef _WIN32
  if (relist >= dirs_.size() / 4 && relist > 0) {
    dirs_by_id_.clear();
    for (IndexDir* dir : dirs_) {
      if (dir->listed) dirs_by_id_.emplace(dir->id.file, dir);
    }
  } else if (relist > 0) {
    for (const OldDirId& old : to_relist) {
      if (old.dir->listed == old.listed && (!old.listed || old.dir->id.file == old.file)) continue;
      if (old.listed) {
        auto range = dirs_by_id_.equal_range(old.file);
        for (auto it = range.first; it != range.second; ++it) {
          if (it->second == old.dir) {
            dirs_by_id_.erase(it);
            break;
          }
        }
      }
      if (old.dir->listed) dirs_by_id_.emplace(old.dir->id.file, old.dir);
    }
  }
#endif
  StrSort(res.begin(), res.end(), IsCaseSensitive(git_index_));
  auto StrEq = [](const char* a, const char* b) { return !strcmp(a, b); };
  res.erase(std::unique(res.begin(), res.end(), StrEq), res.end());
  return res;
}

}  // namespace gitstatus
