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

#include <time.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <git2.h>

#include "check.h"
#include "dir.h"
#include "git.h"
#include "git_cmd.h"
#include "logging.h"
#include "options.h"
#include "pipe_server.h"
#include "print.h"
#include "repo.h"
#include "repo_cache.h"
#include "request.h"
#include "response.h"
#include "scope_guard.h"
#include "thread_pool.h"
#include "timer.h"

namespace gitstatus {
namespace {

using namespace std::string_literals;

ssize_t CurrentPid() {
#ifdef _WIN32
  return static_cast<ssize_t>(GetCurrentProcessId());
#else
  return static_cast<ssize_t>(getpid());
#endif
}

bool DotGitExists(const std::string& sub_dir) {
  std::string marker = sub_dir + "/.git";
#ifdef _WIN32
  Stat st;
  return LStat(marker.c_str(), st);
#else
  struct stat st;
  return lstat(marker.c_str(), &st) == 0;
#endif
}

struct SubmoduleTask {
  std::string rel_path;
  git_oid expected_oid = {};
  bool conflicted = false;
  Repo* repo = nullptr;
};

ThreadPool* SubmoduleThreadPool(size_t num_threads) {
  static std::unique_ptr<ThreadPool> pool;
  if (!pool) {
    size_t n = std::min<size_t>(std::max<size_t>(num_threads, 1), 16);
    pool = std::make_unique<ThreadPool>(n);
  }
  return pool.get();
}

// Calls f(0), ..., f(n - 1), concurrently if there is a pool. Rethrows an error from any of them.
void ParallelFor(ThreadPool* pool, size_t n, const std::function<void(size_t)>& f) {
  if (!pool || n < 2) {
    for (size_t i = 0; i != n; ++i) f(i);
    return;
  }
  std::atomic<size_t> next{0};
  std::atomic<bool> error{false};
  for (size_t t = std::min(n, pool->num_threads()); t; --t) {
    pool->Schedule([&] {
      try {
        for (size_t i; (i = next++) < n;) f(i);
      } catch (const Exception&) {
        error = true;
      }
    });
  }
  pool->Wait();
  if (error) throw Exception();
}

// Appends the submodules of `root`, one nesting level at a time.
void CollectSubmoduleTasks(RepoCache& cache, ThreadPool* pool, Repo* root,
                           const std::string& root_workdir, bool root_refreshed, bool recursive,
                           std::vector<SubmoduleTask>& out) {
  constexpr int kMaxSubmoduleDepth = 16;
  struct Parent {
    Repo* repo;
    std::string workdir;
    std::string prefix;
  };
  struct Child {
    const Parent* parent;
    const Gitlink* link;
    RepoCache::Found found;
  };
  std::unordered_set<Repo*> visited = {root};
  std::vector<Parent> parents = {{root, root_workdir, ""}};
  for (int depth = 0; !parents.empty(); ++depth) {
    std::vector<const std::vector<Gitlink>*> links(parents.size());
    ParallelFor(pool, parents.size(), [&](size_t i) {
      links[i] = &parents[i].repo->GetGitlinks(depth || !root_refreshed);
    });
    std::vector<Child> children;
    for (size_t i = 0; i != parents.size(); ++i) {
      for (const Gitlink& link : *links[i]) children.push_back({&parents[i], &link, {}});
    }
    // Never report a truncated recursive query as a complete, clean tree.
    VERIFY(depth < kMaxSubmoduleDepth || children.empty()) << "Submodule nesting limit exceeded";

    ParallelFor(pool, children.size(), [&](size_t i) {
      std::string dir = children[i].parent->workdir + "/" + children[i].link->path;
      if (!DotGitExists(dir)) return;
      try {
        children[i].found = cache.Find(dir, false);
      } catch (const Exception&) {
      }
    });

    std::vector<Parent> next;
    for (Child& child : children) {
      const Parent& parent = *child.parent;
      Repo* repo = nullptr;
      try {
        repo = cache.Add(std::move(child.found));
      } catch (const Exception&) {
      }
      if (repo == parent.repo) repo = nullptr;
      std::string path =
          parent.prefix.empty() ? child.link->path : parent.prefix + "/" + child.link->path;
      if (recursive && repo && visited.insert(repo).second) {
        StringView workdir(git_repository_workdir(repo->repo()));
        if (workdir.len > 1 && workdir.ptr[workdir.len - 1] == '/') --workdir.len;
        if (workdir.len) next.push_back({repo, std::string(workdir.ptr, workdir.len), path});
      }
      out.push_back({std::move(path), child.link->oid, child.link->conflicted, repo});
    }
    parents = std::move(next);
  }
}

}  // namespace

void BumpRefreshEpoch() {
  static int refresh_epoch = 0;
  git_libgit2_opts(GIT_OPT_SET_REFRESH_EPOCH, ++refresh_epoch);
}

// Git estimates abbreviation width from packed objects, including those of alternates. Read just
// the 12-byte PACK headers, without enumerating objects or commits. Packs are named after their
// contents, so remember the counts: opening hundreds of files on every request is slow on Windows.
unsigned AbbrevWidth(git_repository* repo, git_config* cfg) {
  int32_t configured;
  if (!git_config_get_int32(&configured, cfg, "core.abbrev") &&
      configured >= 4 && configured <= GIT_OID_HEXSZ) return configured;
  int enabled;
  if (!git_config_get_bool(&enabled, cfg, "core.abbrev") && !enabled) return GIT_OID_HEXSZ;

  static std::mutex mutex;
  static std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> cache;
  std::lock_guard<std::mutex> lock(mutex);
  uint64_t count = 0;
  for (const std::string& objects_dir : ObjectDirs(repo)) {
    std::string dir = objects_dir + "/pack/";
    Arena arena;
    std::vector<char*> files;
#ifdef _WIN32
    if (!ListDir(WidePath(dir.c_str()), arena, files, true)) continue;
#else
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) continue;
    ON_SCOPE_EXIT(=) { close(fd); };
    if (!ListDir(fd, arena, files, false, true)) continue;
#endif
    if (cache.size() >= 64 && !cache.count(dir)) cache.clear();
    std::unordered_map<std::string, uint32_t>& known = cache[dir];
    std::unordered_map<std::string, uint32_t> current;  // Without deleted packs.
    for (const char* name : files) {
      size_t len = std::strlen(name);
      if (len < 10 || std::strncmp(name, "pack-", 5) || std::strcmp(name + len - 5, ".pack")) continue;
      auto it = known.find(name);
      if (it != known.end()) {
        count += it->second;
        current.insert(*it);
        continue;
      }
      std::string path = dir + name;
#ifdef _WIN32
      FILE* file = _wfopen(WidePath(path.c_str()).c_str(), L"rb");
#else
      FILE* file = std::fopen(path.c_str(), "rb");
#endif
      if (!file) continue;
      ON_SCOPE_EXIT(=) { std::fclose(file); };
      unsigned char header[12];
      if (std::fread(header, 1, sizeof(header), file) == sizeof(header) &&
          !std::memcmp(header, "PACK", 4)) {
        uint32_t objects =
            (uint32_t(header[8]) << 24) | (header[9] << 16) | (header[10] << 8) | header[11];
        count += objects;
        current.emplace(name, objects);
      }
    }
    known = std::move(current);
  }
  unsigned width = 0;
  for (; count; count >>= 2) ++width;
  return std::max(7u, width);
}

namespace {

// libgit2 lacks --contains. Search first-parent chains breadth first for
// tag~N names. Bound the work on repositories with unrelated tag histories.
std::string ContainingTag(git_repository* repo, const git_oid* target) {
  git_reference_iterator* iter = nullptr;
  if (git_reference_iterator_glob_new(&iter, repo, "refs/tags/*")) return {};
  ON_SCOPE_EXIT(=) { git_reference_iterator_free(iter); };
  struct Candidate {
    std::string tag;
    git_oid oid;
    size_t distance;
  };
  constexpr size_t limit = 4096;
  std::vector<Candidate> queue;
  git_reference* ref = nullptr;
  while (queue.size() < limit && !git_reference_next(&ref, iter)) {
    ON_SCOPE_EXIT(=) { git_reference_free(ref); };
    git_object* commit = nullptr;
    if (git_reference_peel(&commit, ref, GIT_OBJECT_COMMIT)) continue;
    ON_SCOPE_EXIT(=) { git_object_free(commit); };
    queue.push_back({git_reference_name(ref) + 10, *git_object_id(commit), 0});
  }
  std::unordered_set<std::string> seen;
  for (size_t i = 0; i < queue.size(); ++i) {
    const Candidate& c = queue[i];
    if (git_oid_equal(&c.oid, target)) return c.tag + "~" + std::to_string(c.distance);
    if (queue.size() == limit || !seen.insert(git_oid_tostr_s(&c.oid)).second) continue;
    git_commit* commit = nullptr;
    if (git_commit_lookup(&commit, repo, &c.oid)) continue;
    ON_SCOPE_EXIT(=) { git_commit_free(commit); };
    if (const git_oid* parent = git_commit_parent_id(commit, 0))
      queue.push_back({c.tag, *parent, c.distance + 1});
  }
  return {};
}

// A description depends on the commit and the ref set that produced it (`refs/tags/*` for tag
// strategies and ContainingTag, or all `refs/*` for GIT_DESCRIBE_ALL).
// Skip caching when history can deepen or the snapshot would be large.
std::string DescriptionKey(git_repository* repo, const git_oid* oid, const char* glob) {
  if (git_repository_is_shallow(repo)) return {};
  git_reference_iterator* iter = nullptr;
  int rc = glob ? git_reference_iterator_glob_new(&iter, repo, glob)
                : git_reference_iterator_new(&iter, repo);
  if (rc) return {};
  ON_SCOPE_EXIT(=) { git_reference_iterator_free(iter); };
  std::string key(git_oid_tostr_s(oid));
  git_reference* ref = nullptr;
  while (!(rc = git_reference_next(&ref, iter))) {
    ON_SCOPE_EXIT(=) { git_reference_free(ref); };
    const char* name = git_reference_name(ref);
    const git_oid* target = git_reference_target(ref);
    git_reference* resolved = nullptr;
    ON_SCOPE_EXIT(&) {
      if (resolved) git_reference_free(resolved);
    };
    if (!target) {
      if (glob) return {};
      if (git_reference_resolve(&resolved, ref) != 0) continue;
      target = git_reference_target(resolved);
      if (!target) continue;
    }
    key.append(name).push_back('\0');
    key.append(reinterpret_cast<const char*>(target->id), GIT_OID_RAWSZ);
    if (key.size() > 4 * 1024 * 1024) return {};
  }
  return rc == GIT_ITEROVER ? key : std::string();
}

std::string DescribeSubmodule(Repo* sub, git_config* cfg, const git_oid* oid) {
  git_repository* repo = sub->repo();
  auto render = [&](git_describe_result* result) {
    // Abbreviation width and uniqueness can change even without a ref update.
    git_describe_format_options format = GIT_DESCRIBE_FORMAT_OPTIONS_INIT;
    format.abbreviated_size = AbbrevWidth(repo, cfg);
    git_buf buf = {};
    ON_SCOPE_EXIT(&) { git_buf_dispose(&buf); };
    if (git_describe_format(&buf, result, &format)) return std::string();
    return std::string(buf.ptr, buf.size);
  };
  auto& cache = sub->description();
  std::string tag_key;
  if (!cache.tag_key.empty()) {
    tag_key = DescriptionKey(repo, oid, "refs/tags/*");
    if (!tag_key.empty() && cache.tag_key == tag_key) {
      if (cache.result) return render(cache.result.get());
      if (!cache.text.empty()) return cache.text;
    }
  } else if (!cache.all_key.empty() && cache.result) {
    std::string all_key = DescriptionKey(repo, oid, nullptr);
    if (!all_key.empty() && cache.all_key == all_key) return render(cache.result.get());
  }
  cache.tag_key.clear();
  cache.all_key.clear();
  cache.text.clear();
  cache.result.reset();
  if (tag_key.empty()) tag_key = DescriptionKey(repo, oid, "refs/tags/*");
  git_object* commit = nullptr;
  if (git_object_lookup(&commit, repo, oid, GIT_OBJECT_COMMIT)) return {};
  ON_SCOPE_EXIT(=) { git_object_free(commit); };
  // An annotated ancestor takes precedence even over an exact lightweight tag.
  for (auto strategy : {GIT_DESCRIBE_DEFAULT, GIT_DESCRIBE_TAGS, GIT_DESCRIBE_ALL}) {
    if (strategy == GIT_DESCRIBE_ALL) {
      std::string contains = ContainingTag(repo, oid);
      if (!contains.empty()) {
        if (!tag_key.empty()) {
          cache.tag_key = std::move(tag_key);
          cache.text = contains;
        }
        return contains;
      }
    }
    git_describe_options opts = GIT_DESCRIBE_OPTIONS_INIT;
    opts.describe_strategy = strategy;
    opts.show_commit_oid_as_fallback = strategy == GIT_DESCRIBE_ALL;
    git_describe_result* result = nullptr;
    if (git_describe_commit(&result, commit, &opts)) continue;
    if (strategy != GIT_DESCRIBE_ALL && !tag_key.empty()) {
      cache.tag_key = std::move(tag_key);
      cache.result.reset(result);
      return render(result);
    }
    if (strategy == GIT_DESCRIBE_ALL) {
      std::string all_key = DescriptionKey(repo, oid, nullptr);
      if (!all_key.empty()) {
        cache.all_key = std::move(all_key);
        cache.result.reset(result);
        return render(result);
      }
    }
    ON_SCOPE_EXIT(=) { git_describe_result_free(result); };
    return render(result);
  }
  return {};
}

SubmoduleResult ScanSubmodule(const SubmoduleTask& task, bool diff, bool describe, bool need_tags,
                              bool want_untracked) {
  SubmoduleResult res;
  res.path = task.rel_path;
  res.expected_oid = git_oid_tostr_s(&task.expected_oid);
  if (task.conflicted) res.state = 'U';
  if (!task.repo) return res;

#ifdef _WIN32
  ON_SCOPE_EXIT(&) { task.repo->ReleaseObjectDatabase(); };
#endif

  try {
    git_config* cfg = nullptr;
    VERIFY(!git_repository_config_snapshot(&cfg, task.repo->repo())) << GitError();
    ON_SCOPE_EXIT(=) { git_config_free(cfg); };

    git_reference* head = Head(task.repo->repo());
    if (!head) {
      if (!task.conflicted) res.state = '+';
      return res;
    }
    ON_SCOPE_EXIT(=) { git_reference_free(head); };

    const git_oid* head_target = git_reference_target(head);
    std::future<std::string> tag;
    if (!describe && need_tags) tag = task.repo->GetTagName(head_target);
    ON_SCOPE_EXIT(&) {
      if (tag.valid()) {
        try {
          tag.wait();
        } catch (const Exception&) {
        }
      }
    };

    if (head_target) res.head_oid = git_oid_tostr_s(head_target);
    res.branch = LocalBranchName(head);
    res.action = RepoState(task.repo->repo());

    if (!task.conflicted) {
      res.state = (head_target && git_oid_equal(head_target, &task.expected_oid)) ? '=' : '+';
    }

    if (diff) {
      IndexStats sub_stats =
          task.repo->GetIndexStats(head_target, cfg, false, true, want_untracked, true);
      res.staged = sub_stats.num_staged;
      res.unstaged = sub_stats.num_unstaged;
      res.conflicted = sub_stats.num_conflicted;
      res.untracked = sub_stats.num_untracked;
    }

    if (!describe && need_tags) res.tag = tag.get();
    else if (describe && head_target) res.tag = DescribeSubmodule(task.repo, cfg, head_target);
  } catch (const Exception&) {
    if (!task.conflicted) res.state = '-';
  }
  return res;
}

// Counts each changed nested submodule as a change of the submodule around it, like Git: only
// untracked files stay untracked content. The results are sorted by path.
void PropagateChanges(std::vector<SubmoduleResult>& results) {
  std::unordered_map<std::string, size_t> index;
  for (size_t i = 0; i != results.size(); ++i) index[results[i].path] = i;
  for (size_t i = results.size(); i--;) {
    SubmoduleResult& child = results[i];
    std::string path = child.path;
    for (size_t slash; (slash = path.rfind('/')) != std::string::npos;) {
      path.resize(slash);
      auto it = index.find(path);
      if (it == index.end()) continue;
      child.nested = true;
      if (child.state == '-') break;
      SubmoduleResult& parent = results[it->second];
      // Parent scanned with skip_gitlinks=true, so count both moved commits and dirty content.
      if (child.state == '+' ||
          (child.state == '=' && (child.staged || child.unstaged || child.conflicted))) {
        ++parent.unstaged;
      }
      if (child.untracked) ++parent.untracked;
      break;
    }
  }
}

}  // namespace

// Scans for changes include nested submodules even if not `recursive`.
std::vector<SubmoduleResult> ScanSubmodules(const Options& opts, RepoCache& cache, Repo* root,
                                            StringView root_workdir, bool root_refreshed,
                                            bool diff, bool recursive, bool describe,
                                            bool need_tags, bool want_untracked) {
  std::vector<SubmoduleTask> tasks;
  ThreadPool* pool = opts.num_threads > 1 ? SubmoduleThreadPool(opts.num_threads) : nullptr;
  CollectSubmoduleTasks(cache, pool, root, std::string(root_workdir.ptr, root_workdir.len),
                        root_refreshed, recursive || diff, tasks);

  std::vector<SubmoduleResult> results(tasks.size());
  size_t initialized = 0;
  for (const SubmoduleTask& t : tasks) {
    if (t.repo) ++initialized;
  }

  if (initialized <= 1 || !pool) {
    for (size_t i = 0; i != tasks.size(); ++i) {
      results[i] = ScanSubmodule(tasks[i], diff, describe, need_tags, want_untracked);
    }
  } else {
    // Use a separate outer pool so inner GlobalThreadPool() calls in GetIndexStats/GetTagName
    // can never deadlock. Run duplicate Repo* pointers (if any) serially.
    std::unordered_set<Repo*> scheduled_repos;
    std::vector<size_t> serial_indices;
    for (size_t i = 0; i != tasks.size(); ++i) {
      if (!tasks[i].repo || !scheduled_repos.insert(tasks[i].repo).second) {
        serial_indices.push_back(i);
        continue;
      }
      pool->Schedule([&, i]() {
        results[i] = ScanSubmodule(tasks[i], diff, describe, need_tags, want_untracked);
      });
    }
    pool->Wait();
    for (size_t i : serial_indices) {
      results[i] = ScanSubmodule(tasks[i], diff, describe, need_tags, want_untracked);
    }
  }

  std::sort(results.begin(), results.end(),
            [](const SubmoduleResult& a, const SubmoduleResult& b) { return a.path < b.path; });
  if (diff) PropagateChanges(results);
  return results;
}

ConfigMap ReadConfig(git_config* cfg, const char* regexp) {
  ConfigMap res;
  git_config_iterator* iter = nullptr;
  if (git_config_iterator_glob_new(&iter, cfg, regexp)) return res;
  ON_SCOPE_EXIT(=) { git_config_iterator_free(iter); };
  git_config_entry* entry = nullptr;
  while (!git_config_next(&entry, iter)) res[entry->name] = entry->value ? entry->value : "true";
  return res;
}

// The settings in .gitmodules of the repository in the directory.
ConfigMap ReadGitmodules(const std::string& dir) {
  git_config* cfg = nullptr;
  if (git_config_open_ondisk(&cfg, (dir + "/.gitmodules").c_str())) return {};
  ON_SCOPE_EXIT(=) { git_config_free(cfg); };
  return ReadConfig(cfg, "^submodule\\..*\\.(path|ignore)$");
}

// If the setting is submodule.<name>.<suffix>, returns true and sets the name.
bool SubmoduleName(const std::string& key, const char* suffix, std::string& name) {
  constexpr size_t kPrefix = 10;  // "submodule."
  size_t len = std::strlen(suffix);
  if (key.size() <= kPrefix + len || key.compare(0, kPrefix, "submodule.") ||
      key.compare(key.size() - len, len, suffix)) {
    return false;
  }
  name = key.substr(kPrefix, key.size() - kPrefix - len);
  return true;
}

ConfigMap ReadOutputSettings(git_config* cfg) {
  ConfigMap settings = ReadConfig(
      cfg,
      "^(status|color|column|log|advice)\\."
      "|^(alias\\.(s|su|sf)|branch\\.sort|tag\\.sort|format\\.pretty|i18n\\.logoutputencoding)$"
      "|^diff\\.(ignoresubmodules|relative|orderfile)$"
      "|^submodule\\.(.*\\.)?(active|ignore|update)$");
  std::string name;
  for (auto it = settings.begin(); it != settings.end();) {
    // `git submodule init` writes these defaults for every submodule.
    bool is_default = (SubmoduleName(it->first, ".active", name) && it->second == "true") ||
                      (SubmoduleName(it->first, ".update", name) && it->second == "checkout");
    it = is_default ? settings.erase(it) : std::next(it);
  }
  return settings;
}

RepoHints ComputeHints(git_config* cfg, const std::string& workdir,
                       const std::vector<SubmoduleResult>& subs) {
  RepoHints res;
  ConfigMap& settings = res.settings;
  settings = ReadOutputSettings(cfg);

  std::string name;
  std::unordered_map<std::string, std::string> names;  // By path
  std::unordered_set<std::string> excluded;
  auto exclude_ignored = [&](const ConfigMap& config) {
    for (const auto& kv : config) {
      if (!SubmoduleName(kv.first, ".ignore", name)) continue;
      excluded.insert(name);
      settings.insert(kv);
    }
  };
  exclude_ignored(ConfigMap(settings));
  ConfigMap gitmodules = ReadGitmodules(workdir);
  exclude_ignored(gitmodules);
  for (const auto& kv : gitmodules) {
    if (SubmoduleName(kv.first, ".path", name)) names[kv.second] = name;
  }

  auto is_clean = [](const SubmoduleResult& s) {
    return (s.state == '=' || s.state == '+') && !s.head_oid.empty() &&
           !(s.staged || s.unstaged || s.conflicted || s.untracked);
  };
  // Git also applies the settings inside the submodules that it looks at, where a name can mean
  // another submodule.
  for (const SubmoduleResult& s : subs) {
    if (s.state == '-' || is_clean(s)) continue;
    ConfigMap nested = ReadGitmodules(workdir + "/" + s.path);
    exclude_ignored(nested);
    for (const auto& kv : nested) {
      if (SubmoduleName(kv.first, ".path", name)) excluded.insert(name);
    }
  }

  if (!settings.count("diff.ignoresubmodules")) {
    for (const SubmoduleResult& s : subs) {
      auto it = names.find(s.path);
      if (it == names.end() || !is_clean(s) || excluded.count(it->second)) continue;
      // Keep to names that fit on a command line as they are.
      bool plain = std::all_of(it->second.begin(), it->second.end(), [](unsigned char c) {
        return c >= ' ' && c < 127 && !std::strchr("=\"'\\", c);
      });
      if (!plain) continue;
      res.clean_submodules.push_back(it->second);
    }
  }
  return res;
}

namespace {

// Appends two fields that let clients run Git faster, or print its output themselves:
//
//   - The names of the submodules without changed files. For these, submodule.<name>.ignore=dirty
//     saves Git a look without changing its output.
//   - The "<key>=<value>" settings that affect the output of common commands or what
//     `git submodule update` does.
void AppendHints(git_config* cfg, const std::string& workdir,
                 const std::vector<SubmoduleResult>& subs, ResponseWriter& resp) {
  RepoHints hints = ComputeHints(cfg, workdir, subs);
  resp.BeginField();
  for (size_t i = 0; i != hints.clean_submodules.size(); ++i) {
    if (i) resp.AppendRaw('\n');
    resp.AppendSafe(hints.clean_submodules[i]);
  }
  resp.BeginField();
  bool first = true;
  for (const auto& kv : hints.settings) {
    if (!first) resp.AppendRaw('\n');
    first = false;
    resp.AppendSafe(kv.first);
    resp.AppendRaw('=');
    resp.AppendSafe(kv.second);
  }
}

void AppendLocalBranches(git_repository* repo, ResponseWriter& resp) {
  git_branch_iterator* iter = nullptr;
  if (git_branch_iterator_new(&iter, repo, GIT_BRANCH_LOCAL) != 0) return;
  ON_SCOPE_EXIT(=) { git_branch_iterator_free(iter); };

  std::vector<std::string> names;
  git_reference* ref = nullptr;
  git_branch_t type = GIT_BRANCH_LOCAL;
  while (git_branch_next(&ref, &type, iter) == 0) {
    const char* name = nullptr;
    if (git_branch_name(&name, ref) == 0 && name) names.emplace_back(name);
    git_reference_free(ref);
  }
  std::sort(names.begin(), names.end());
  for (size_t i = 0; i != names.size(); ++i) {
    if (i) resp.AppendRaw('\n');
    resp.AppendSafe(names[i]);
  }
}

void AppendTags(Repo* repo, ResponseWriter& resp) {
  std::vector<std::string> names;
  git_strarray loose = {nullptr, 0};
  if (git_tag_list(&loose, repo->repo()) == 0) {
    ON_SCOPE_EXIT(&) { git_strarray_dispose(&loose); };
    names.reserve(loose.count);
    for (size_t i = 0; i != loose.count; ++i) {
      if (loose.strings[i]) names.emplace_back(loose.strings[i]);
    }
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  for (size_t i = 0; i != names.size(); ++i) {
    if (i) resp.AppendRaw('\n');
    resp.AppendSafe(names[i]);
  }
}

void AppendStashes(git_repository* repo, ResponseWriter& resp) {
  std::vector<std::string> entries;
  auto cb = [](size_t index, const char* message, const git_oid*, void* payload) -> int {
    auto* out = static_cast<std::vector<std::string>*>(payload);
    std::string line = "stash@{" + std::to_string(index) + "}: ";
    if (message) {
      std::string msg(message);
      while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
      line += msg;
    }
    out->push_back(std::move(line));
    return 0;
  };
  if (git_stash_foreach(repo, cb, &entries) != 0) return;
  for (size_t i = 0; i != entries.size(); ++i) {
    if (i) resp.AppendRaw('\n');
    resp.AppendSafe(entries[i]);
  }
}

}  // namespace

std::string ShortOid(git_odb* odb, const git_oid& oid, size_t len) {
  char full[GIT_OID_HEXSZ + 1];
  git_oid_tostr(full, sizeof(full), &oid);
  if (odb) {
    git_oid found;
    while (len < GIT_OID_HEXSZ) {
      git_oid prefix;
      if (git_oid_fromstrn(&prefix, full, len) != 0) break;
      int rc = git_odb_exists_prefix(&found, odb, &prefix, len);
      if (rc == 0) break;
      if (rc == GIT_EAMBIGUOUS) {
        ++len;
        continue;
      }
      break;
    }
  }
  return std::string(full, len);
}

// The first paragraph on one line, like `git log --format=%s`. git_commit_summary() also
// collapses the indentation of continuation lines.
std::string CommitSubject(const char* message) {
  std::string res;
  for (const char* line = message; line && *line;) {
    const char* eol = std::strchr(line, '\n');
    size_t len = eol ? eol - line : std::strlen(line);
    while (len && std::strchr(" \t\r", line[len - 1])) --len;
    if (len) {
      if (!res.empty()) res += ' ';
      res.append(line, len);
    } else if (!res.empty()) {
      break;
    }
    line = eol ? eol + 1 : nullptr;
  }
  return res;
}

namespace {

void AppendLog(Repo* r, git_config* cfg, const git_oid* head_target, const std::string& head_branch,
               size_t max_count, bool decorate, ResponseWriter& resp) {
  git_repository* repo = r->repo();
  if (!head_target || max_count == 0) return;

  git_revwalk* walk = nullptr;
  if (git_revwalk_new(&walk, repo) != 0) return;
  ON_SCOPE_EXIT(=) { git_revwalk_free(walk); };

  // Git's default log order is reverse chronological. Topological ordering
  // walks the whole graph even when only one commit was requested.
  if (git_revwalk_push(walk, head_target) != 0) return;

  struct LogEntry {
    std::string hex;
    std::string short_oid;
    std::string summary;
  };

  git_odb* odb = nullptr;
  if (git_repository_odb(&odb, repo) != 0) odb = nullptr;
  ON_SCOPE_EXIT(=) {
    if (odb) git_odb_free(odb);
  };

  const unsigned width = AbbrevWidth(repo, cfg);
  std::vector<LogEntry> entries;
  entries.reserve(max_count);
  std::unordered_set<std::string> wanted;
  git_oid oid;
  while (entries.size() < max_count && git_revwalk_next(&oid, walk) == 0) {
    git_commit* commit = nullptr;
    if (git_commit_lookup(&commit, repo, &oid) != 0) continue;
    std::string summary = CommitSubject(git_commit_message(commit));
    git_commit_free(commit);

    std::string hex(git_oid_tostr_s(&oid));
    wanted.insert(hex);
    entries.push_back({std::move(hex), ShortOid(odb, oid, width), std::move(summary)});
  }
  if (entries.empty()) return;

  // Full ref names and labels by commit.
  std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> decos;
  if (decorate) {

    git_reference_iterator* iter = nullptr;
    if (git_reference_iterator_new(&iter, repo) == 0) {
      ON_SCOPE_EXIT(=) { git_reference_iterator_free(iter); };
      git_reference* ref = nullptr;
      while (git_reference_next(&ref, iter) == 0) {
        ON_SCOPE_EXIT(=) { git_reference_free(ref); };
        const char* name = git_reference_name(ref);
        git_reference* resolved = nullptr;
        if (git_reference_type(ref) == GIT_REFERENCE_SYMBOLIC &&
            git_reference_resolve(&resolved, ref) != 0) continue;
        ON_SCOPE_EXIT(=) { git_reference_free(resolved); };
        const git_oid* target = git_reference_target(resolved ? resolved : ref);
        if (!name || !target) continue;

        auto match_target = [&](const git_oid* commit_oid) {
          std::string hex(git_oid_tostr_s(commit_oid));
          if (!wanted.count(hex)) return;
          if (std::strncmp(name, "refs/heads/", 11) == 0) {
            if (head_branch != name + 11) decos[hex].emplace_back(name, name + 11);
          } else if (std::strncmp(name, "refs/tags/", 10) == 0) {
            decos[hex].emplace_back(name, std::string("tag: ") + (name + 10));
          } else if (std::strncmp(name, "refs/remotes/", 13) == 0) {
            decos[hex].emplace_back(name, name + 13);
          }
        };

        if (std::strncmp(name, "refs/tags/", 10) == 0) {
          if (const git_oid* peeled = git_reference_target_peel(ref)) {
            match_target(peeled);
          } else if (wanted.count(git_oid_tostr_s(target))) {
            match_target(target);
          } else {
            git_object* commit = nullptr;
            if (git_reference_peel(&commit, ref, GIT_OBJECT_COMMIT) == 0) {
              match_target(git_object_id(commit));
              git_object_free(commit);
            }
          }
        } else if (std::strncmp(name, "refs/heads/", 11) == 0 ||
                   std::strncmp(name, "refs/remotes/", 13) == 0) {
          match_target(target);
        }
      }
    }

  }

  for (size_t i = 0; i != entries.size(); ++i) {
    if (i) resp.AppendRaw('\n');
    resp.AppendSafe(entries[i].short_oid);
    resp.AppendRaw('\t');
    // The walk starts at HEAD, which comes first.
    bool first = !(decorate && i == 0);
    if (!first) resp.AppendSafe(head_branch.empty() ? "HEAD" : "HEAD -> " + head_branch);
    auto it = decos.find(entries[i].hex);
    if (it != decos.end()) {
      auto& list = it->second;
      // Git lists the other refs in reverse order of their full names. The
      // iterator above returns all loose refs before the packed ones.
      std::sort(list.rbegin(), list.rend());
      for (const auto& ref : list) {
        if (!first) resp.AppendRaw(',');
        first = false;
        resp.AppendSafe(ref.second);
      }
    }
    resp.AppendRaw('\t');
    resp.AppendSafe(entries[i].summary);
  }
}

void ProcessRequest(const Options& opts, RepoCache& cache, Request req,
                    std::string* output = nullptr, bool* shutdown = nullptr) {
  Timer timer;
  ON_SCOPE_EXIT(&) { timer.Report("request"); };

  if (req.dir == "::ping") {
    ResponseWriter resp(req.id, output);
    resp.Print(Version());
    resp.Print(CurrentPid());
    resp.Dump("ping");
    return;
  }
  if (req.dir == "::shutdown") {
    ResponseWriter resp(req.id, output);
    if (shutdown) *shutdown = true;
    resp.Dump("shutdown");
    return;
  }
  if (req.dir == "::git" || req.dir == "::eol") {
    std::string reply;
    if (req.dir == "::git") {
      ProcessGitCommand(opts, cache, req, reply);
    } else {
      ProcessEolQuery(cache, req, reply);
    }
    if (output) {
      *output = std::move(reply);
    } else {
      std::cout.write(reply.data(), reply.size()) << std::flush;
    }
    return;
  }

  ResponseWriter resp(req.id, output);
  // Finish background work and release Windows packfiles before the client can run Git again.
  bool success = false;
  ON_SCOPE_EXIT(&) {
    if (success) resp.Dump("with git status");
  };

  // Read config files and the HEAD tree for submodules once per request, not on every lookup.
  BumpRefreshEpoch();

  Repo* repo = cache.Open(req.dir, req.from_dotgit);
  if (!repo) return;
#ifdef _WIN32
  ON_SCOPE_EXIT(&) { repo->ReleaseObjectDatabase(); };
#endif

  git_config* cfg;
  VERIFY(!git_repository_config_snapshot(&cfg, repo->repo())) << GitError();
  ON_SCOPE_EXIT(=) { git_config_free(cfg); };

  // Symbolic reference if and only if the repo is empty.
  git_reference* head = Head(repo->repo());
  if (!head) return;
  ON_SCOPE_EXIT(=) { git_reference_free(head); };

  // Null if and only if the repo is empty.
  const git_oid* head_target = git_reference_target(head);

  // Looking up tags may take some time. Do it in the background while we check for stuff.
  // Note that GetTagName() doesn't access index, so it'll overlap with index reading and
  // parsing.
  std::future<std::string> tag = repo->GetTagName(head_target);
  ON_SCOPE_EXIT(&) {
    if (tag.valid()) {
      try {
        tag.wait();
      } catch (const Exception&) {
      }
    }
  };

  // Repository working directory. Absolute; no trailing slash. E.g., "/home/romka/gitstatus".
  StringView workdir(git_repository_workdir(repo->repo()));
  if (workdir.len == 0) return;
  if (workdir.len > 1 && workdir.ptr[workdir.len - 1] == '/') --workdir.len;
  resp.Print(workdir);

  // Revision. Either 40 hex digits or an empty string for empty repo.
  resp.Print(head_target ? git_oid_tostr_s(head_target) : "");

  // Local branch name (e.g., "master") or empty string if not on a branch.
  resp.Print(LocalBranchName(head));

  // Remote tracking branch or null.
  RemotePtr remote = GetRemote(repo->repo(), head);

  // Tracking remote branch name (e.g., "master") or empty string if there is no tracking remote.
  resp.Print(remote ? remote->branch : "");

  // Tracking remote name (e.g., "origin") or empty string if there is no tracking remote.
  resp.Print(remote ? remote->name : "");

  // Tracking remote URL or empty string if there is no tracking remote.
  resp.Print(remote ? remote->url : "");

  // Repository state, A.K.A. action. For example, "merge".
  resp.Print(RepoState(repo->repo()));

  IndexStats stats;
  // Look for staged, unstaged and untracked. This is where most of the time is spent.
  if (req.diff) stats = repo->GetIndexStats(head_target, cfg, req.paths);

  // The number of commits in `ref..HEAD` (ahead) or `HEAD..ref` (behind).
  // Deepening a shallow repository changes the counts of the same commits.
  int shallow = -1;
  auto Count = [&](const git_reference* ref, bool ahead) {
    const git_oid* target = git_reference_target(ref);
    if (head_target && target) {
      if (shallow < 0) shallow = git_repository_is_shallow(repo->repo()) != 0;
      return ahead ? repo->CountCommits(*target, *head_target, shallow != 0)
                   : repo->CountCommits(*head_target, *target, shallow != 0);
    }
    const char* name = git_reference_name(ref);
    return CountRange(repo->repo(), ahead ? name + "..HEAD"s : "HEAD.."s + name);
  };

  // The number of files in the index.
  resp.Print(stats.index_size);
  // The number of staged changes. At most opts.max_num_staged.
  resp.Print(stats.num_staged);
  // The number of unstaged changes. At most opts.max_num_unstaged. 0 if index is too large.
  resp.Print(stats.num_unstaged);
  // The number of conflicted changes. At most opts.max_num_conflicted. 0 if index is too large.
  resp.Print(stats.num_conflicted);
  // The number of untracked changes. At most opts.max_num_untracked. 0 if index is too large.
  resp.Print(stats.num_untracked);

  if (remote && remote->ref) {
    // Number of commits we are ahead of upstream. Non-negative integer.
    resp.Print(Count(remote->ref, true));
    // Number of commits we are behind upstream. Non-negative integer.
    resp.Print(Count(remote->ref, false));
  } else {
    resp.Print("0");
    resp.Print("0");
  }

  // Number of stashes. Non-negative integer.
  resp.Print(NumStashes(repo->repo()));

  // Tag that points to HEAD (e.g., "v4.2") or empty string if there aren't any. The same as
  // `git describe --tags --exact-match`.
  resp.Print(tag.get());

  // The number of unstaged deleted files. At most stats.num_unstaged.
  resp.Print(stats.num_unstaged_deleted);
  // The number of staged new files. At most stats.num_staged.
  resp.Print(stats.num_staged_new);
  // The number of staged deleted files. At most stats.num_staged.
  resp.Print(stats.num_staged_deleted);

  // Push remote or null.
  PushRemotePtr push_remote = GetPushRemote(repo->repo(), head);

  // Push remote name (e.g., "origin") or empty string if there is no push remote.
  resp.Print(push_remote ? push_remote->name : "");

  // Push remote URL or empty string if there is no push remote.
  resp.Print(push_remote ? push_remote->url : "");

  if (push_remote && push_remote->ref) {
    // Number of commits we are ahead of push remote. Non-negative integer.
    resp.Print(Count(push_remote->ref, true));
    // Number of commits we are behind upstream. Non-negative integer.
    resp.Print(Count(push_remote->ref, false));
  } else {
    resp.Print("0");
    resp.Print("0");
  }

  // The number of files in the index with skip-worktree bit set.
  resp.Print(stats.num_skip_worktree);
  // The number of files in the index with assume-unchanged bit set.
  resp.Print(stats.num_assume_unchanged);

  if (head_target) {
    const CommitMessage& msg = repo->GetCommitMessage(*head_target);
    resp.Print(msg.encoding);
    resp.Print(StringView(msg.summary.data(),
                          std::min(msg.summary.size(), opts.max_commit_summary_length)));
  } else {
    resp.Print("");
    resp.Print("");
  }

  // Optional field 30: changed file paths ("<code> <path>", '\n'-separated).
  bool want_log = req.log_count > 0 || req.hints;
  bool want_stashes = req.stashes || want_log;
  bool want_tags = req.tags || want_stashes;
  bool want_branches = req.branches || want_tags;
  bool want_subs = req.submodules || want_branches;
  bool want_paths = req.paths || want_subs;

  if (want_paths) {
    resp.BeginField();
    if (req.paths) {
      for (size_t i = 0; i != stats.changes.size(); ++i) {
        if (i) resp.AppendRaw('\n');
        resp.AppendSafe(StringView(stats.changes[i].code, 2));
        resp.AppendRaw(' ');
        resp.AppendSafe(stats.changes[i].path);
      }
    }
  }

  // Optional field 31: submodules ('\n'-separated lines of 11 '\t'-separated fields).
  std::vector<SubmoduleResult> subs;
  if (req.submodules || (req.hints && req.diff)) {
    subs = ScanSubmodules(opts, cache, repo, workdir, req.diff, req.diff,
                          req.recursive_submodules, req.describe_submodules);
  }
  if (want_subs) {
    resp.BeginField();
    if (req.submodules) {
      bool first = true;
      for (const SubmoduleResult& s : subs) {
        if (s.nested && !req.recursive_submodules) continue;
        if (!first) resp.AppendRaw('\n');
        first = false;
        resp.AppendSafe(s.path);
        resp.AppendRaw('\t');
        resp.AppendRaw(s.state);
        resp.AppendRaw('\t');
        resp.AppendSafe(s.expected_oid);
        resp.AppendRaw('\t');
        resp.AppendSafe(s.head_oid);
        resp.AppendRaw('\t');
        resp.AppendSafe(s.branch);
        resp.AppendRaw('\t');
        resp.AppendSafe(s.tag);
        resp.AppendRaw('\t');
        resp.AppendSafe(s.action);
        resp.AppendRaw('\t');
        resp.AppendInt(s.staged);
        resp.AppendRaw('\t');
        resp.AppendInt(s.unstaged);
        resp.AppendRaw('\t');
        resp.AppendInt(s.conflicted);
        resp.AppendRaw('\t');
        resp.AppendInt(s.untracked);
      }
    }
  }

  // Optional field 32: local branches ('\n'-separated, sorted).
  if (want_branches) {
    resp.BeginField();
    if (req.branches) AppendLocalBranches(repo->repo(), resp);
  }

  // Optional field 33: tags ('\n'-separated, sorted).
  if (want_tags) {
    resp.BeginField();
    if (req.tags) AppendTags(repo, resp);
  }

  // Optional field 34: stashes ('\n'-separated "stash@{i}: <msg>").
  if (want_stashes) {
    resp.BeginField();
    if (req.stashes) AppendStashes(repo->repo(), resp);
  }

  // Optional field 35: recent log entries ('\n'-separated "<short_oid>\t<decos>\t<summary>").
  if (want_log) {
    resp.BeginField();
    if (req.log_count) {
      AppendLog(repo, cfg, head_target, LocalBranchName(head), req.log_count, req.log_decorate, resp);
    }
  }

  // Optional fields 36 and 37.
  if (req.hints) {
    AppendHints(cfg, std::string(workdir.ptr, workdir.len), req.diff ? subs : decltype(subs)(), resp);
  }

  success = true;
}

int GitStatus(int argc, char** argv) {
  tzset();
#ifdef _WIN32
  _setmode(fileno(stdin), _O_BINARY);
  _setmode(fileno(stdout), _O_BINARY);
#endif
  Options opts = ParseOptions(argc, argv);
  g_min_log_level = opts.log_level;
  for (int i = 0; i != argc; ++i) LOG(INFO) << "argv[" << i << "]: " << Print(argv[i]);
  RepoCache cache(opts);

  InitGlobalThreadPool(opts.num_threads);
  VERIFY(git_libgit2_init() > 0) << GitError();
  // The daemon opens many repositories by path, without GIT_REPOSITORY_OPEN_FROM_ENV.
  // Respect Git's system config opt-out without letting GIT_DIR redirect requests.
  if (const char* value = std::getenv("GIT_CONFIG_NOSYSTEM")) {
    int disabled = 0;
    if (git_config_parse_bool(&disabled, value) == 0 && disabled) {
      VERIFY(git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, GIT_CONFIG_LEVEL_SYSTEM, "") == 0);
#ifdef _WIN32
      VERIFY(git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, GIT_CONFIG_LEVEL_PROGRAMDATA, "") == 0);
#endif
    }
  }
  git_libgit2_opts(GIT_OPT_ENABLE_STRICT_HASH_VERIFICATION, 0);
  git_libgit2_opts(GIT_OPT_DISABLE_INDEX_CHECKSUM_VERIFICATION, 1);
  git_libgit2_opts(GIT_OPT_DISABLE_INDEX_FILEPATH_VALIDATION, 1);

  if (!opts.pipe_name.empty()) {
    return RunPipeServer(opts, cache, [&](Request req, std::string& response, bool& shutdown) {
      LOG(INFO) << "Processing request: " << req;
      try {
        ProcessRequest(opts, cache, std::move(req), &response, &shutdown);
        LOG(INFO) << "Successfully processed request";
      } catch (const Exception&) {
        LOG(ERROR) << "Error processing request";
      }
    });
  }

  RequestReader reader(fileno(stdin), opts.lock_fd, opts.parent_pid);
  while (true) {
    try {
      Request req;
      if (reader.ReadRequest(req)) {
        LOG(INFO) << "Processing request: " << req;
        bool shutdown = false;
        try {
          ProcessRequest(opts, cache, req, nullptr, &shutdown);
          LOG(INFO) << "Successfully processed request: " << req;
        } catch (const Exception&) {
          LOG(ERROR) << "Error processing request: " << req;
        }
        if (shutdown) return 0;
      } else if (opts.repo_ttl >= Duration()) {
        cache.Free(Clock::now() - opts.repo_ttl);
      }
    } catch (const Exception&) {
    }
  }
}

}  // namespace
}  // namespace gitstatus

int main(int argc, char** argv) { return gitstatus::GitStatus(argc, argv); }
