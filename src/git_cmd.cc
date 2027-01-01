// Copyright 2026 Someguy8315.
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

#include "git_cmd.h"

#include <git2/sys/repository.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dir.h"
#include "git.h"
#include "logging.h"
#include "scope_guard.h"
#include "serialization.h"
#include "stat.h"

namespace gitstatus {
namespace {

constexpr char kGroupSep = 29;  // ascii 29 separates args within a parallel command
constexpr size_t kMaxDiffPaths = 10;
constexpr size_t kMaxDiffHeadPaths = 50;
constexpr size_t kMaxAddPaths = 200;
constexpr size_t kMaxTreeDiffFiles = 300;
constexpr size_t kMaxTreeDiffNames = 20000;  // For --name-only and --name-status.
// Longer names can be shortened by --stat in narrow terminals.
constexpr size_t kMaxStatName = 38;
#ifdef _WIN32
constexpr size_t kMaxCmdLineBytes = 24000;
#else
constexpr size_t kMaxCmdLineBytes = 100000;
#endif

const char* const kGreen = "\x1b[32m";
const char* const kRed = "\x1b[31m";
const char* const kCyan = "\x1b[36m";
const char* const kYellow = "\x1b[33m";
const char* const kBoldCyan = "\x1b[1;36m";
const char* const kBoldGreen = "\x1b[1;32m";
const char* const kBoldRed = "\x1b[1;31m";
const char* const kBoldYellow = "\x1b[1;33m";
const char* const kReset = "\x1b[m";

// ---------------------------------------------------------------------------
// Wire reply builders
// ---------------------------------------------------------------------------

void ReplyFallback(const std::string& id, std::string& out) {
  out.clear();
  out.append(id);
  out.push_back(kFieldSep);
  out.push_back('F');
  out.push_back(kMsgSep);
}

void ReplyDone(const std::string& id, int exit_code, const std::string& payload, std::string& out) {
  if (payload.find(kMsgSep) != std::string::npos) {
    ReplyFallback(id, out);
    return;
  }
  out.clear();
  out.append(id);
  out.push_back(kFieldSep);
  out.push_back('D');
  out.push_back(kFieldSep);
  out.append(std::to_string(exit_code));
  out.push_back(kFieldSep);
  out.append(payload);
  out.push_back(kMsgSep);
}

bool FitsCmdLine(const std::vector<std::string>& args) {
  size_t total = 0;
  for (const std::string& a : args) {
    if (a.find(kFieldSep) != std::string::npos || a.find(kMsgSep) != std::string::npos) {
      return false;
    }
    total += a.size() + 4;
    if (total > kMaxCmdLineBytes) return false;
  }
  return true;
}

void ReplyRewriteKind(const std::string& id, char kind, const std::vector<std::string>& args,
                      std::string& out) {
  if (!FitsCmdLine(args)) {
    ReplyFallback(id, out);
    return;
  }
  out.clear();
  out.append(id);
  out.push_back(kFieldSep);
  out.push_back(kind);
  for (const std::string& a : args) {
    out.push_back(kFieldSep);
    out.append(a);
  }
  out.push_back(kMsgSep);
}

void ReplyParallel(const std::string& id, int jobs,
                   const std::vector<std::vector<std::string>>& cmds, std::string& out) {
  out.clear();
  out.append(id);
  out.push_back(kFieldSep);
  out.push_back('P');
  out.push_back(kFieldSep);
  out.append(std::to_string(jobs));
  for (const std::vector<std::string>& cmd : cmds) {
    if (!FitsCmdLine(cmd)) {
      ReplyFallback(id, out);
      return;
    }
    out.push_back(kFieldSep);
    for (size_t i = 0; i != cmd.size(); ++i) {
      if (cmd[i].find(kGroupSep) != std::string::npos) {
        ReplyFallback(id, out);
        return;
      }
      if (i) out.push_back(kGroupSep);
      out.append(cmd[i]);
    }
  }
  out.push_back(kMsgSep);
}

// ---------------------------------------------------------------------------
// Path & filesystem helpers
// ---------------------------------------------------------------------------

bool StartsWith(const std::string& s, const char* prefix) {
  size_t len = std::strlen(prefix);
  return s.size() >= len && s.compare(0, len, prefix) == 0;
}

bool EndsWith(const std::string& s, const char* suffix) {
  size_t len = std::strlen(suffix);
  return s.size() >= len && s.compare(s.size() - len, len, suffix) == 0;
}

std::string ToLowerAscii(const std::string& s) {
  std::string r = s;
  for (char& c : r) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return r;
}

bool EqualsPath(const std::string& a, const std::string& b) {
#ifdef _WIN32
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i != a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
#else
  return a == b;
#endif
}

bool HasPathPrefix(const std::string& path, const std::string& prefix) {
  if (path.size() < prefix.size()) return false;
  if (!EqualsPath(path.substr(0, prefix.size()), prefix)) return false;
  return path.size() == prefix.size() || path[prefix.size()] == '/';
}

std::string TrimTrailingSlashes(std::string s) {
  while (s.size() > 1 && s.back() == '/') {
#ifdef _WIN32
    if (s.size() == 3 && s[1] == ':') break;
#endif
    s.pop_back();
  }
  return s;
}

bool PathStat(const std::string& path, Stat& st) {
#ifdef _WIN32
  return LStat(path.c_str(), st);
#else
  return lstat(path.c_str(), &st) == 0;
#endif
}

bool IsDirectory(const std::string& path) {
#ifdef _WIN32
  std::wstring w = WidePath(path.c_str());
  DWORD attrs = GetFileAttributesW(w.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool FileExists(const std::string& path) {
  Stat st;
  return PathStat(path, st);
}

bool IsAbsolutePath(const std::string& p) {
  if (p.empty()) return false;
  if (p[0] == '/') return true;
#ifdef _WIN32
  if (p[0] == '\\') return true;
  if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') return true;
#endif
  return false;
}

std::string NormalizeSlashes(std::string s) {
#ifdef _WIN32
  std::replace(s.begin(), s.end(), '\\', '/');
#endif
  return s;
}

// Resolves `rel` against `base` (both forward-slash) into a normalized absolute path.
bool ResolveDir(const std::string& base, const std::string& rel, std::string& out) {
  std::string combined = NormalizeSlashes(rel);
  if (!IsAbsolutePath(combined)) {
    std::string b = TrimTrailingSlashes(NormalizeSlashes(base));
    combined = b + "/" + combined;
  }
#ifdef _WIN32
  std::string win = combined;
  std::replace(win.begin(), win.end(), '/', '\\');
  int wlen = MultiByteToWideChar(CP_UTF8, 0, win.data(), static_cast<int>(win.size()), nullptr, 0);
  if (wlen <= 0) return false;
  std::wstring wpath(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, win.data(), static_cast<int>(win.size()), &wpath[0], wlen);
  DWORD need = GetFullPathNameW(wpath.c_str(), 0, nullptr, nullptr);
  if (need == 0) return false;
  std::wstring wfull(need, L'\0');
  DWORD got = GetFullPathNameW(wpath.c_str(), need, &wfull[0], nullptr);
  if (got == 0 || got >= need) return false;
  wfull.resize(got);
  int ulen = WideCharToMultiByte(CP_UTF8, 0, wfull.data(), static_cast<int>(wfull.size()), nullptr,
                                 0, nullptr, nullptr);
  if (ulen <= 0) return false;
  out.resize(static_cast<size_t>(ulen));
  WideCharToMultiByte(CP_UTF8, 0, wfull.data(), static_cast<int>(wfull.size()), &out[0], ulen,
                      nullptr, nullptr);
  std::replace(out.begin(), out.end(), '\\', '/');
  out = TrimTrailingSlashes(out);
  return IsDirectory(out);
#else
  char resolved[PATH_MAX];
  if (!realpath(combined.c_str(), resolved)) return false;
  out = TrimTrailingSlashes(resolved);
  return IsDirectory(out);
#endif
}

bool IsInsideDotGit(const std::string& target_dir, const std::string& workdir) {
  std::string td = TrimTrailingSlashes(target_dir);
  std::string wd = TrimTrailingSlashes(workdir);
  if (!HasPathPrefix(td, wd)) return false;
  if (td.size() == wd.size()) return false;
  std::string rest = td.substr(wd.size() + 1);
  size_t pos = 0;
  while (pos < rest.size()) {
    size_t slash = rest.find('/', pos);
    std::string seg =
        slash == std::string::npos ? rest.substr(pos) : rest.substr(pos, slash - pos);
    if (EqualsPath(seg, ".git")) return true;
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return false;
}

bool GetCwdRelative(const std::string& target_dir, const std::string& workdir, std::string& rel) {
  std::string td = TrimTrailingSlashes(target_dir);
  std::string wd = TrimTrailingSlashes(workdir);
  if (!HasPathPrefix(td, wd)) return false;
  if (td.size() == wd.size()) {
    rel.clear();
    return true;
  }
  rel = td.substr(wd.size() + 1);
  return true;
}

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> parts;
  size_t pos = 0;
  while (true) {
    size_t next = s.find(sep, pos);
    if (next == std::string::npos) {
      parts.push_back(s.substr(pos));
      break;
    }
    parts.push_back(s.substr(pos, next - pos));
    pos = next + 1;
  }
  return parts;
}

std::string ToDisplayPath(const std::string& cwd_rel, const std::string& repo_path) {
  if (cwd_rel.empty()) return repo_path;
  std::vector<std::string> cwd = Split(cwd_rel, '/');
  std::vector<std::string> parts = Split(repo_path, '/');
  // The last element is either a filename or empty after an untracked directory's trailing slash.
  size_t limit = parts.size() > 0 ? parts.size() - 1 : 0;
  size_t same = 0;
  while (same < cwd.size() && same < limit && EqualsPath(cwd[same], parts[same])) ++same;
  std::string out;
  for (size_t i = same; i < cwd.size(); ++i) out.append("../");
  for (size_t i = same; i < parts.size(); ++i) {
    if (i > same) out.push_back('/');
    out.append(parts[i]);
  }
  return out.empty() ? std::string("./") : out;
}

bool IsPlainAsciiPath(const std::string& p) {
  for (unsigned char c : p) {
    if (c < 0x20 || c >= 0x7f) return false;
  }
  return true;
}

std::string QuoteIfNeeded(const std::string& path, bool quote_spaces) {
  bool need = false;
  for (unsigned char c : path) {
    if (c == '"' || c == '\\' || (quote_spaces && c == ' ')) {
      need = true;
      break;
    }
  }
  if (!need) return path;
  std::string out;
  out.reserve(path.size() + 4);
  out.push_back('"');
  for (char c : path) {
    if (c == '"' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

bool DirHasEntries(const std::string& dir) {
#ifdef _WIN32
  std::wstring w = WidePath(dir.c_str());
  if (w.empty()) return false;
  if (w.back() != L'\\') w.push_back(L'\\');
  w.push_back(L'*');
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(w.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  ON_SCOPE_EXIT(=) { FindClose(h); };
  do {
    if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) return true;
  } while (FindNextFileW(h, &fd));
  return false;
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return false;
  ON_SCOPE_EXIT(=) { closedir(d); };
  while (struct dirent* e = readdir(d)) {
    if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) return true;
  }
  return false;
#endif
}

bool DirHasPrefixFile(const std::string& dir, const char* prefix) {
  size_t plen = std::strlen(prefix);
#ifdef _WIN32
  std::wstring w = WidePath(dir.c_str());
  if (w.empty()) return false;
  if (w.back() != L'\\') w.push_back(L'\\');
  std::wstring wpat = w;
  for (size_t i = 0; i != plen; ++i) wpat.push_back(static_cast<wchar_t>(prefix[i]));
  wpat.push_back(L'*');
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  FindClose(h);
  return true;
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return false;
  ON_SCOPE_EXIT(=) { closedir(d); };
  while (struct dirent* e = readdir(d)) {
    if (std::strncmp(e->d_name, prefix, plen) == 0) return true;
  }
  return false;
#endif
}

std::string ReadSmallFile(const std::string& path, size_t max_bytes = 256 * 1024) {
#ifdef _WIN32
  FILE* fp = _wfopen(WidePath(path.c_str()).c_str(), L"rb");
#else
  FILE* fp = std::fopen(path.c_str(), "rb");
#endif
  if (!fp) return {};
  ON_SCOPE_EXIT(=) { std::fclose(fp); };
  std::string buf;
  char chunk[4096];
  while (buf.size() < max_bytes) {
    size_t n = std::fread(chunk, 1, std::min(sizeof(chunk), max_bytes - buf.size()), fp);
    if (n == 0) break;
    buf.append(chunk, n);
  }
  return buf;
}

std::string ReadFileTail(const std::string& path, size_t max_bytes = 8192) {
#ifdef _WIN32
  FILE* fp = _wfopen(WidePath(path.c_str()).c_str(), L"rb");
#else
  FILE* fp = std::fopen(path.c_str(), "rb");
#endif
  if (!fp) return {};
  ON_SCOPE_EXIT(=) { std::fclose(fp); };
  if (std::fseek(fp, 0, SEEK_END) != 0) return {};
  long sz = std::ftell(fp);
  if (sz <= 0) return {};
  long start = sz > static_cast<long>(max_bytes) ? sz - static_cast<long>(max_bytes) : 0;
  if (std::fseek(fp, start, SEEK_SET) != 0) return {};
  std::string buf(static_cast<size_t>(sz - start), '\0');
  size_t got = std::fread(&buf[0], 1, buf.size(), fp);
  buf.resize(got);
  return buf;
}

bool HasLinkedWorktrees(git_repository* repo) {
  const char* common = git_repository_commondir(repo);
  if (!common || !*common) return false;
  std::string wt = std::string(common) + "worktrees";
  return DirHasEntries(wt);
}

bool HasBranchConfig(git_config* cfg, const std::string& branch) {
  if (branch.empty()) return false;
  git_config_entry* e = nullptr;
  std::string k1 = "branch." + branch + ".remote";
  if (git_config_get_entry(&e, cfg, k1.c_str()) == 0) {
    git_config_entry_free(e);
    return true;
  }
  std::string k2 = "branch." + branch + ".merge";
  if (git_config_get_entry(&e, cfg, k2.c_str()) == 0) {
    git_config_entry_free(e);
    return true;
  }
  return false;
}

// Returns true when HEAD is detached directly at `tag` via `checkout: moving from ... to <tag>`.
bool CheckedOutTag(git_repository* repo, const std::string& commit, const std::string& tag) {
  if (tag.empty() || commit.empty() || StartsWith(tag, "refs/") || tag == "HEAD") return false;
  const char* gitdir = git_repository_path(repo);
  if (!gitdir) return false;
  if (HasLinkedWorktrees(repo) || FileExists(std::string(gitdir) + "BISECT_START")) return false;
  std::string tail = ReadFileTail(std::string(gitdir) + "logs/HEAD", 4096);
  while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.pop_back();
  if (tail.empty()) return false;
  size_t nl = tail.rfind('\n');
  if (nl == std::string::npos && tail.size() >= 4096) return false;
  std::string last = nl == std::string::npos ? tail : tail.substr(nl + 1);
  size_t tab = last.find('\t');
  if (tab == std::string::npos || tab <= 2 * commit.size() + 2) return false;
  if (last.compare(commit.size(), commit.size() + 2, " " + commit + " ") != 0) return false;
  std::string msg = last.substr(tab + 1);
  static const char kPrefix[] = "checkout: moving from ";
  if (!StartsWith(msg, kPrefix)) return false;
  size_t to = msg.rfind(" to ");
  if (to == std::string::npos) return false;
  return msg.substr(to + 4) == tag;
}

// ---------------------------------------------------------------------------
// Config-safety and option predicates
// ---------------------------------------------------------------------------

bool IsDisplayOverride(const std::string& kv) {
  size_t eq = kv.find('=');
  if (eq == std::string::npos || eq == 0) return false;
  std::string key = ToLowerAscii(kv.substr(0, eq));
  if (key == "core.quotepath" || key == "status.relativepaths" || key == "log.date") return true;
  if (key == "color.ui" || key == "color.status" || key == "color.diff" || key == "color.branch" ||
      key == "color.decorate" || key == "color.grep") {
    return true;
  }
  if (key == "diff.algorithm" || key == "diff.renames" || key == "diff.noprefix" ||
      key == "diff.colormoved") {
    return true;
  }
  if (StartsWith(key, "submodule.") && EndsWith(key, ".ignore")) return true;
  return false;
}

enum class PlainDomain {
  kStatus,
  kDiff,
  kLog,
  kBranch,
  kTag,
  kStashList,
};

bool KeyAffectsDomain(const std::string& key, PlainDomain domain) {
  switch (domain) {
    case PlainDomain::kStatus:
      return StartsWith(key, "status.") ||
             (StartsWith(key, "advice.") && key != "advice.detachedhead") ||
             StartsWith(key, "diff.") ||
             (StartsWith(key, "submodule.") && EndsWith(key, ".ignore"));
    case PlainDomain::kDiff:
      return StartsWith(key, "diff.") ||
             (StartsWith(key, "submodule.") && EndsWith(key, ".ignore"));
    case PlainDomain::kLog:
      return StartsWith(key, "log.") || key == "format.pretty" || StartsWith(key, "i18n.");
    case PlainDomain::kBranch:
      return key == "branch.sort";
    case PlainDomain::kTag:
      return key == "tag.sort";
    case PlainDomain::kStashList:
      return StartsWith(key, "log.");
  }
  return false;
}

bool HasPlainConfig(const ConfigMap& settings, PlainDomain domain, bool tty) {
  for (const auto& kv : settings) {
    const std::string& key = kv.first;
    const std::string& val = kv.second;
    if (StartsWith(key, "color.") || StartsWith(key, "column.")) {
      bool plain;
      if (tty) {
        if (StartsWith(key, "color.")) {
          plain = (val == "auto" || val == "true");
        } else {
          plain = (val == "never");
        }
      } else {
        plain = ToLowerAscii(val).find("always") == std::string::npos;
      }
      if (!plain) return false;
    } else if (KeyAffectsDomain(key, domain)) {
      return false;
    }
  }
  return true;
}

bool HasSetting(const ConfigMap& settings, const char* key, const char* expected_val) {
  auto it = settings.find(key);
  return it != settings.end() && it->second == expected_val;
}

bool ParseNonNegInt(const std::string& s, int& out) {
  if (s.empty()) return false;
  int v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    if (v > 1000000) return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

bool IsShortFlagContaining(const std::string& a, const char* chars) {
  if (a.size() < 2 || a[0] != '-' || a[1] == '-') return false;
  for (size_t i = 1; i != a.size(); ++i) {
    if (!std::isalpha(static_cast<unsigned char>(a[i]))) return false;
  }
  for (size_t i = 1; i != a.size(); ++i) {
    if (std::strchr(chars, a[i])) return true;
  }
  return false;
}

bool HasQuietOption(const std::vector<std::string>& args, size_t start) {
  for (size_t i = start; i < args.size(); ++i) {
    if (args[i] == "--quiet" || IsShortFlagContaining(args[i], "q")) return true;
  }
  return false;
}

bool HasMergeOption(const std::vector<std::string>& args, size_t start) {
  for (size_t i = start; i < args.size(); ++i) {
    if (args[i] == "--merge" || StartsWith(args[i], "--conflict") ||
        IsShortFlagContaining(args[i], "m")) {
      return true;
    }
  }
  return false;
}

// Whether Git looks for changed files in submodules where submodule.<name>.ignore=dirty helps.
bool LooksForChanges(const std::string& subcmd, const std::vector<std::string>& args, size_t start,
                     bool allow_writes) {
  if (subcmd == "status" || subcmd == "s" || subcmd == "diff") return true;
  if (subcmd == "diff-files" || subcmd == "diff-index") {
    for (size_t i = start; i < args.size(); ++i) {
      if (args[i] == "--cached" || args[i] == "--staged") return false;
    }
    return true;
  }
  if (subcmd == "describe") {
    for (size_t i = start; i < args.size(); ++i) {
      if (StartsWith(args[i], "--dirty")) return true;
    }
    return false;
  }
  if (!allow_writes) return false;
  if (subcmd == "commit") {
    for (size_t i = start; i < args.size(); ++i) {
      const std::string& a = args[i];
      if (a == "--all" || StartsWith(a, "--message") || StartsWith(a, "--file") ||
          StartsWith(a, "--no-edit") || IsShortFlagContaining(a, "amFC")) {
        return false;
      }
      if (a.size() >= 2 && a[0] == '-' && a[1] != '-' &&
          (a[1] == 'm' || a[1] == 'F' || a[1] == 'C')) {
        return false;
      }
    }
    return true;
  }
  if (subcmd == "switch" || subcmd == "checkout") {
    for (size_t i = start; i < args.size(); ++i) {
      const std::string& a = args[i];
      if (a == "--") return false;
      if (a.size() >= 2 && a[0] == '-' && a[1] != '-' && std::strchr("bBcCp", a[1])) return false;
    }
    return !HasQuietOption(args, start) || HasMergeOption(args, start);
  }
  if (subcmd == "stash") {
    if (start < args.size() && (args[start] == "pop" || args[start] == "apply")) {
      return !HasQuietOption(args, start + 1);
    }
    return start == args.size() || (!args[start].empty() && args[start][0] == '-') ||
           args[start] == "push";
  }
  return false;
}

bool IsSafeDiffFlag(const std::string& a) {
  static const char* const kFlags[] = {
      "--stat",         "--shortstat",        "--numstat",           "--name-only",
      "--name-status",  "--summary",          "--compact-summary",   "--color",
      "--no-color",     "--color=always",     "--color=auto",        "--color=never",
      "--check",        "--exit-code",        "--quiet",             "--raw",
      "-w",             "--ignore-all-space", "-b",                  "--ignore-space-change",
      "--ignore-space-at-eol", "--ignore-cr-at-eol", "--ignore-blank-lines", "--no-ext-diff",
      "-p",             "--patch",            "--word-diff",         "--histogram",
      "--patience",     "--minimal",          "-M",                  "--find-renames",
      "--no-renames",
  };
  for (const char* f : kFlags) {
    if (a == f) return true;
  }
  if (StartsWith(a, "-U") && a.size() > 2) {
    int n = 0;
    return ParseNonNegInt(a.substr(2), n);
  }
  if (StartsWith(a, "--unified=") && a.size() > 10) {
    int n = 0;
    return ParseNonNegInt(a.substr(10), n);
  }
  return StartsWith(a, "--stat=") || StartsWith(a, "--diff-filter=");
}

// ---------------------------------------------------------------------------
// Submodule ordering & parent lookup
// ---------------------------------------------------------------------------

// Sorts submodules in Git's depth-first order: nested submodules immediately follow their parent,
// even when a top-level sibling (e.g. `a-b`) sorts lexicographically between `a` and `a/nested`.
std::vector<const SubmoduleResult*> SubmodulesInGitOrder(const std::vector<SubmoduleResult>& subs) {
  std::unordered_set<std::string> all_paths;
  all_paths.reserve(subs.size());
  for (const SubmoduleResult& s : subs) all_paths.insert(s.path);

  std::unordered_map<std::string, std::vector<const SubmoduleResult*>> children;
  for (const SubmoduleResult& s : subs) {
    std::string parent;
    size_t pos = s.path.rfind('/');
    while (pos != std::string::npos) {
      std::string cand = s.path.substr(0, pos);
      if (all_paths.count(cand)) {
        parent = cand;
        break;
      }
      pos = cand.rfind('/');
    }
    children[parent].push_back(&s);
  }
  for (auto& kv : children) {
    std::sort(kv.second.begin(), kv.second.end(),
              [](const SubmoduleResult* a, const SubmoduleResult* b) { return a->path < b->path; });
  }

  std::vector<const SubmoduleResult*> out;
  out.reserve(subs.size());
  std::function<void(const std::string&)> dfs = [&](const std::string& parent) {
    auto it = children.find(parent);
    if (it == children.end()) return;
    for (const SubmoduleResult* s : it->second) {
      out.push_back(s);
      dfs(s->path);
    }
  };
  dfs("");
  return out;
}

std::string FindParentSubmodule(const std::string& path,
                                const std::unordered_set<std::string>& all_paths) {
  size_t pos = path.rfind('/');
  while (pos != std::string::npos) {
    std::string cand = path.substr(0, pos);
    if (all_paths.count(cand)) return cand;
    pos = cand.rfind('/');
  }
  return {};
}

std::string OutermostGitlink(const std::string& path,
                             const std::unordered_set<std::string>& all_paths) {
  size_t slash = path.find('/');
  while (slash != std::string::npos) {
    std::string prefix = path.substr(0, slash);
    if (all_paths.count(prefix)) return prefix;
    slash = path.find('/', slash + 1);
  }
  return path;
}

// ---------------------------------------------------------------------------
// Status formatting helpers
// ---------------------------------------------------------------------------

struct PathStatus {
  char x = ' ';
  char y = ' ';
  std::string submodule_detail;
  bool new_commits = false;
  bool modified_content = false;
  bool untracked_content = false;
  std::string v2;  // Everything before the path in --porcelain=v2.
};

// The mode that Git gives a changed file in the working tree. See ce_mode_from_stat() in Git.
uint32_t WorktreeMode(const Stat& st, uint32_t index_mode, const RepoCaps& caps) {
  if (S_ISDIR(st.st_mode)) return GIT_FILEMODE_COMMIT;
  if (!S_ISREG(st.st_mode)) return GIT_FILEMODE_LINK;
  if (!caps.has_symlinks && index_mode == GIT_FILEMODE_LINK) return index_mode;
  if (!caps.trust_filemode) {
    return index_mode == GIT_FILEMODE_BLOB_EXECUTABLE ? index_mode : GIT_FILEMODE_BLOB;
  }
  return (st.st_mode & 0100) ? GIT_FILEMODE_BLOB_EXECUTABLE : GIT_FILEMODE_BLOB;
}

// Fills in the --porcelain=v2 fields of changed tracked files. Returns false on anything unusual.
bool DescribeV2Entries(Repo* repo, const git_oid* head_target, const std::string& workdir,
                       std::map<std::string, PathStatus>& tracked) {
  if (tracked.empty()) return true;
  git_index* index = repo->git_index_ptr();
  if (!index) return false;
  const RepoCaps caps(repo->repo(), index);

  git_tree* tree = nullptr;
  ON_SCOPE_EXIT(&) { git_tree_free(tree); };
  if (head_target) {
    git_commit* commit = nullptr;
    if (git_commit_lookup(&commit, repo->repo(), head_target) != 0) return false;
    ON_SCOPE_EXIT(=) { git_commit_free(commit); };
    if (git_commit_tree(&tree, commit) != 0) return false;
  }

  for (auto& kv : tracked) {
    const std::string& path = kv.first;
    PathStatus& ps = kv.second;
    uint32_t head_mode = 0, index_mode = 0, worktree_mode = 0;
    git_oid head_oid = {}, index_oid = {};

    const git_index_entry* entry = git_index_get_bypath(index, path.c_str(), 0);
    if ((entry == nullptr) != (ps.x == 'D')) return false;
    if (entry) {
      if (entry->flags_extended & GIT_INDEX_ENTRY_INTENT_TO_ADD) return false;
      index_mode = entry->mode;
      index_oid = entry->id;
    }

    if (ps.x == ' ') {
      head_mode = index_mode;
      head_oid = index_oid;
    } else if (ps.x != 'A') {
      git_tree_entry* head_entry = nullptr;
      if (!tree || git_tree_entry_bypath(&head_entry, tree, path.c_str()) != 0) return false;
      ON_SCOPE_EXIT(=) { git_tree_entry_free(head_entry); };
      head_mode = git_tree_entry_filemode(head_entry);
      head_oid = *git_tree_entry_id(head_entry);
    }

    if (ps.y == ' ') {
      worktree_mode = index_mode;
    } else if (ps.y != 'D') {
      Stat st;
      if (!PathStat(workdir + "/" + path, st)) return false;
      worktree_mode = WorktreeMode(st, index_mode, caps);
    }

    std::string sub = "N...";
    if (head_mode == GIT_FILEMODE_COMMIT || index_mode == GIT_FILEMODE_COMMIT ||
        worktree_mode == GIT_FILEMODE_COMMIT) {
      sub = {'S', ps.new_commits ? 'C' : '.', ps.modified_content ? 'M' : '.',
             ps.untracked_content ? 'U' : '.'};
    }
    char modes[32];
    std::snprintf(modes, sizeof(modes), "%06o %06o %06o ", static_cast<unsigned>(head_mode),
                  static_cast<unsigned>(index_mode), static_cast<unsigned>(worktree_mode));
    ps.v2 = {'1', ' ', ps.x == ' ' ? '.' : ps.x, ps.y == ' ' ? '.' : ps.y, ' '};
    ps.v2 += sub + ' ' + modes;
    ps.v2.append(git_oid_tostr_s(&head_oid)).push_back(' ');
    ps.v2.append(git_oid_tostr_s(&index_oid)).push_back(' ');
  }
  return true;
}

const char* StatusLabel(char code) {
  switch (code) {
    case 'A':
      return "new file:   ";
    case 'D':
      return "deleted:    ";
    case 'T':
      return "typechange: ";
    default:
      return "modified:   ";
  }
}

std::string FormatShortBranchHeader(const std::string& branch, const std::string& commit,
                                    const std::string& remote, const std::string& remote_branch,
                                    size_t ahead, size_t behind, bool color) {
  auto g = [&](const std::string& s) {
    return color ? (std::string(kGreen) + s + kReset) : s;
  };
  auto r = [&](const std::string& s) {
    return color ? (std::string(kRed) + s + kReset) : s;
  };
  if (branch.empty()) {
    return color ? (std::string("## ") + kRed + "HEAD (no branch)" + kReset) : "## HEAD (no branch)";
  }
  if (commit.empty()) return "## No commits yet on " + g(branch);
  if (remote.empty() || remote_branch.empty()) return "## " + g(branch);
  std::string upstream = remote == "." ? remote_branch : (remote + "/" + remote_branch);
  std::string base = "## " + g(branch) + "..." + r(upstream);
  if (ahead == 0 && behind == 0) return base;
  if (ahead > 0 && behind == 0) return base + " [ahead " + g(std::to_string(ahead)) + "]";
  if (ahead == 0 && behind > 0) return base + " [behind " + r(std::to_string(behind)) + "]";
  return base + " [ahead " + g(std::to_string(ahead)) + ", behind " + r(std::to_string(behind)) +
         "]";
}

bool ResolveStatusPathspecs(const std::vector<std::string>& raw, const std::string& target_dir,
                            const std::string& workdir, std::vector<std::string>& out) {
  out.clear();
  for (const std::string& spec : raw) {
    if (spec.empty() || spec[0] == ':') return false;
    if (spec.find('*') != std::string::npos || spec.find('?') != std::string::npos ||
        spec.find('[') != std::string::npos) {
      return false;
    }
    std::string norm = NormalizeSlashes(spec);
    if (norm == "." || norm == "./") {
      std::string rel;
      if (!GetCwdRelative(target_dir, workdir, rel)) return false;
      out.push_back(rel);
      continue;
    }
    std::string joined = IsAbsolutePath(norm) ? norm : (TrimTrailingSlashes(target_dir) + "/" + norm);
    // Normalize lexical ".." / "." segments without requiring the file to exist on disk.
    std::vector<std::string> segs;
    std::string root_prefix;
    size_t start = 0;
#ifdef _WIN32
    if (joined.size() >= 2 && joined[1] == ':') {
      root_prefix = joined.substr(0, 2);
      start = (joined.size() > 2 && joined[2] == '/') ? 3 : 2;
    } else if (StartsWith(joined, "//")) {
      return false;
    }
#else
    if (!joined.empty() && joined[0] == '/') {
      root_prefix = "/";
      start = 1;
    }
#endif
    size_t pos = start;
    while (pos <= joined.size()) {
      size_t slash = joined.find('/', pos);
      std::string seg =
          slash == std::string::npos ? joined.substr(pos) : joined.substr(pos, slash - pos);
      if (seg == "..") {
        if (segs.empty()) return false;
        segs.pop_back();
      } else if (!seg.empty() && seg != ".") {
        segs.push_back(seg);
      }
      if (slash == std::string::npos) break;
      pos = slash + 1;
    }
    std::string full = root_prefix;
    for (size_t i = 0; i != segs.size(); ++i) {
      if (!full.empty() && full.back() != '/') full.push_back('/');
      full.append(segs[i]);
    }
    std::string rel;
    if (!GetCwdRelative(full, workdir, rel)) return false;
    out.push_back(rel);
  }
  return true;
}

bool MatchesPathspecs(const std::string& repo_path, const std::vector<std::string>& specs) {
  std::string trimmed = repo_path;
  if (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
  for (const std::string& spec : specs) {
    if (spec.empty()) return true;
    if (trimmed == spec) return true;
    if (trimmed.size() > spec.size() && trimmed.compare(0, spec.size(), spec) == 0 &&
        trimmed[spec.size()] == '/') {
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// SkipCleanSubmodules helper
// ---------------------------------------------------------------------------

void DoSkipCleanSubmodules(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
                           const std::string& workdir,
                           const std::vector<std::string>& prefix_args,
                           const std::vector<std::string>& args, size_t subcmd_idx,
                           const std::string& req_id, std::string& out,
                           const RepoHints* precomputed_hints = nullptr) {
  if (!FileExists(workdir + "/.gitmodules")) {
    ReplyFallback(req_id, out);
    return;
  }
  RepoHints local_hints;
  const RepoHints* hints = precomputed_hints;
  if (!hints) {
    std::vector<SubmoduleResult> subs =
        ScanSubmodules(opts, cache, repo, workdir, false, true, false, false, false);
    local_hints = ComputeHints(cfg, workdir, subs);
    hints = &local_hints;
  }
  if (hints->clean_submodules.empty()) {
    ReplyFallback(req_id, out);
    return;
  }
  if (args[subcmd_idx] == "s" && !HasSetting(hints->settings, "alias.s", "status")) {
    ReplyFallback(req_id, out);
    return;
  }
  std::vector<std::string> rw = prefix_args;
  rw.reserve(prefix_args.size() + hints->clean_submodules.size() * 2 + (args.size() - subcmd_idx));
  for (const std::string& name : hints->clean_submodules) {
    rw.push_back("-c");
    rw.push_back("submodule." + name + ".ignore=dirty");
  }
  for (size_t i = subcmd_idx; i < args.size(); ++i) rw.push_back(args[i]);
  ReplyRewriteKind(req_id, 'R', rw, out);
}

// ---------------------------------------------------------------------------
// Subcommand handlers
// ---------------------------------------------------------------------------

bool HandleRevParse(Repo* repo, git_config* cfg, const git_oid* head_target,
                    const std::string& branch, const std::string& workdir,
                    const std::vector<std::string>& args, size_t start,
                    const std::string& req_id, std::string& out) {
  if (start >= args.size()) return false;
  std::vector<int> ops;
  for (size_t i = start; i < args.size();) {
    const std::string& a = args[i];
    if (a == "--show-toplevel") {
      ops.push_back(1);
      ++i;
    } else if (a == "--is-inside-work-tree") {
      ops.push_back(2);
      ++i;
    } else if (a == "--abbrev-ref" && i + 1 < args.size() && args[i + 1] == "HEAD") {
      ops.push_back(3);
      i += 2;
    } else if (a == "HEAD") {
      ops.push_back(4);
      ++i;
    } else if (a == "--short" && i + 1 < args.size() && args[i + 1] == "HEAD") {
      ops.push_back(5);
      i += 2;
    } else {
      return false;
    }
  }
  std::string commit = head_target ? git_oid_tostr_s(head_target) : "";
  std::string payload;
  for (int op : ops) {
    switch (op) {
      case 1:
        payload.append(workdir);
        payload.push_back('\n');
        break;
      case 2:
        payload.append("true\n");
        break;
      case 3:
        if (commit.empty()) return false;
        if (!branch.empty()) {
          // Git prints heads/<name> if a tag shares the branch name.
          git_reference* tag_ref = nullptr;
          if (git_reference_lookup(&tag_ref, repo->repo(), ("refs/tags/" + branch).c_str()) == 0) {
            git_reference_free(tag_ref);
            return false;
          }
        }
        payload.append(branch.empty() ? "HEAD" : branch);
        payload.push_back('\n');
        break;
      case 4:
        if (commit.empty()) return false;
        payload.append(commit);
        payload.push_back('\n');
        break;
      case 5: {
        if (!head_target) return false;
        git_odb* odb = nullptr;
        if (git_repository_odb(&odb, repo->repo()) != 0) odb = nullptr;
        ON_SCOPE_EXIT(=) {
          if (odb) git_odb_free(odb);
        };
        unsigned width = AbbrevWidth(repo->repo(), cfg);
        payload.append(ShortOid(odb, *head_target, width));
        payload.push_back('\n');
        break;
      }
    }
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

// Shortens the target of a symbolic branch like %(symref:short). Returns false when Git might print
// a longer name because the short one is ambiguous.
bool ShortBranchTarget(git_repository* repo, const char* target, std::string& name) {
  static const char* const kPrefixes[] = {"refs/", "refs/tags/", "refs/heads/", "refs/remotes/"};
  std::string full = target ? target : "";
  if (StartsWith(full, "refs/heads/")) {
    name = full.substr(std::strlen("refs/heads/"));
  } else if (StartsWith(full, "refs/remotes/")) {
    name = full.substr(std::strlen("refs/remotes/"));
  } else {
    return false;
  }
  std::vector<std::string> candidates = {"refs/remotes/" + name + "/HEAD"};
  for (const char* prefix : kPrefixes) candidates.push_back(prefix + name);
  for (const std::string& candidate : candidates) {
    if (candidate == full) continue;
    git_reference* ref = nullptr;
    int rc = git_reference_lookup(&ref, repo, candidate.c_str());
    git_reference_free(ref);
    if (rc != GIT_ENOTFOUND) return false;
  }
  return true;
}

// Collects the branches checked out in the main and linked worktrees. Returns false when unsure.
bool ReadWorktreeBranches(git_repository* repo, git_config* cfg, std::set<std::string>& branches) {
  int flag = 0;
  if (git_config_get_bool(&flag, cfg, "core.bare") == 0 && flag) return false;
  if (git_config_get_bool(&flag, cfg, "extensions.worktreeconfig") == 0 && flag) return false;
  git_strarray names = {nullptr, 0};
  if (git_worktree_list(&names, repo) != 0) return false;
  ON_SCOPE_EXIT(&) { git_strarray_dispose(&names); };

  const std::string common = git_repository_commondir(repo);
  std::vector<std::string> heads = {common + "HEAD"};
  for (size_t i = 0; i != names.count; ++i) {
    heads.push_back(common + "worktrees/" + names.strings[i] + "/HEAD");
  }
  for (const std::string& path : heads) {
    std::string head = ReadSmallFile(path);
    while (!head.empty() && std::isspace(static_cast<unsigned char>(head.back()))) head.pop_back();
    git_oid oid;
    if (git_oid_fromstr(&oid, head.c_str()) == 0) continue;  // Detached
    static const char kPrefix[] = "ref: refs/heads/";
    if (!StartsWith(head, kPrefix)) return false;
    git_reference* ref = nullptr;
    int rc = git_reference_lookup(&ref, repo, head.c_str() + std::strlen("ref: "));
    ON_SCOPE_EXIT(=) { git_reference_free(ref); };
    if (rc == GIT_ENOTFOUND) continue;  // Unborn
    if (rc != 0 || git_reference_type(ref) != GIT_REFERENCE_DIRECT) return false;
    branches.insert(head.substr(std::strlen(kPrefix)));
  }
  return true;
}

bool HandleBranch(Repo* repo, git_config* cfg, const git_oid* head_target,
                  const std::string& branch, const std::string& workdir,
                  const std::vector<std::string>& args, size_t start, bool tty,
                  const std::string& req_id, std::string& out) {
  size_t count = args.size() - start;
  if (count == 1 && args[start] == "--show-current") {
    std::string payload = branch.empty() ? "" : (branch + "\n");
    ReplyDone(req_id, 0, payload, out);
    return true;
  }
  bool all = false, remotes = false;
  for (size_t i = start; i != args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "-a" || a == "--all") {
      all = true;
    } else if (a == "-r" || a == "--remotes") {
      remotes = true;
    } else if (a != "-l" && a != "--list") {
      return false;
    }
  }
  if (all && remotes) return false;

  if (!HasPlainConfig(ReadOutputSettings(cfg), PlainDomain::kBranch, tty)) return false;
  std::set<std::string> worktree_branches;
  if (!remotes && HasLinkedWorktrees(repo->repo()) &&
      !ReadWorktreeBranches(repo->repo(), cfg, worktree_branches)) {
    return false;
  }
  std::string payload;
  if (!remotes && head_target && branch.empty()) {
    if (!RepoState(repo->repo()).empty()) return false;
    std::string tag = repo->GetTagName(head_target).get();
    if (!CheckedOutTag(repo->repo(), git_oid_tostr_s(head_target), tag)) return false;
    payload.append("* ");
    if (tty) payload.append(kGreen);
    payload.append("(HEAD detached at " + tag + ")");
    if (tty) payload.append(kReset);
    payload.push_back('\n');
  }

  struct Item {
    bool remote;
    std::string name;
    std::string target;  // Short name of a symbolic ref's target.

    bool operator<(const Item& other) const {
      return remote != other.remote ? other.remote : name < other.name;
    }
  };
  std::vector<Item> items;
  git_branch_iterator* iter = nullptr;
  git_branch_t types = all ? GIT_BRANCH_ALL : remotes ? GIT_BRANCH_REMOTE : GIT_BRANCH_LOCAL;
  if (git_branch_iterator_new(&iter, repo->repo(), types) != 0) return false;
  ON_SCOPE_EXIT(=) { git_branch_iterator_free(iter); };
  while (true) {
    git_reference* ref = nullptr;
    git_branch_t type = GIT_BRANCH_LOCAL;
    int rc = git_branch_next(&ref, &type, iter);
    if (rc == GIT_ITEROVER) break;
    if (rc != 0) return false;
    ON_SCOPE_EXIT(=) { git_reference_free(ref); };
    const char* name = nullptr;
    if (git_branch_name(&name, ref) != 0 || !name) return false;
    Item item = {type == GIT_BRANCH_REMOTE, name, ""};
    if (git_reference_type(ref) == GIT_REFERENCE_SYMBOLIC) {
      git_oid oid;
      int found = git_reference_name_to_id(&oid, repo->repo(), git_reference_name(ref));
      if (found == GIT_ENOTFOUND) continue;  // Git skips dangling symbolic refs.
      if (found != 0) return false;
      if (!ShortBranchTarget(repo->repo(), git_reference_symbolic_target(ref), item.target)) {
        return false;
      }
    }
    items.push_back(std::move(item));
  }
  std::sort(items.begin(), items.end());

  for (const Item& item : items) {
    bool current = !item.remote && item.name == branch;
    bool elsewhere = !current && !item.remote && worktree_branches.count(item.name);
    payload.append(current ? "* " : elsewhere ? "+ " : "  ");
    if (tty && current) payload.append(kGreen);
    if (tty && elsewhere) payload.append(kCyan);
    if (tty && item.remote) payload.append(kRed);
    if (all && item.remote) payload.append("remotes/");
    payload.append(item.name);
    if (tty) payload.append(kReset);
    if (!item.target.empty()) payload.append(" -> " + item.target);
    payload.push_back('\n');
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleTag(Repo* repo, git_config* cfg, const std::string& workdir,
               const std::vector<std::string>& args, size_t start, bool tty,
               const std::string& req_id, std::string& out) {
  size_t count = args.size() - start;
  if (!(count == 0 || (count == 1 && (args[start] == "-l" || args[start] == "--list")))) {
    return false;
  }
  if (!HasPlainConfig(ReadOutputSettings(cfg), PlainDomain::kTag, tty)) return false;
  std::vector<std::string> names;
  git_strarray loose = {nullptr, 0};
  if (git_tag_list(&loose, repo->repo()) != 0) return false;
  ON_SCOPE_EXIT(&) { git_strarray_dispose(&loose); };
  names.reserve(loose.count);
  for (size_t i = 0; i != loose.count; ++i) {
    if (loose.strings[i]) names.emplace_back(loose.strings[i]);
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  std::string payload;
  for (const std::string& t : names) {
    payload.append(t);
    payload.push_back('\n');
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleStashList(Repo* repo, git_config* cfg, const std::string& workdir,
                     const std::vector<std::string>& args, size_t start, bool tty,
                     const std::string& req_id, std::string& out) {
  if (args.size() - start != 1 || args[start] != "list") return false;
  if (!HasPlainConfig(ReadOutputSettings(cfg), PlainDomain::kStashList, tty)) return false;
  std::vector<std::string> entries;
  auto cb = [](size_t index, const char* message, const git_oid*, void* payload) -> int {
    auto* list = static_cast<std::vector<std::string>*>(payload);
    std::string line = "stash@{" + std::to_string(index) + "}: ";
    if (message) {
      std::string msg(message);
      while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
      line += msg;
    }
    list->push_back(std::move(line));
    return 0;
  };
  if (git_stash_foreach(repo->repo(), cb, &entries) != 0) return false;
  std::string payload;
  for (const std::string& e : entries) {
    payload.append(e);
    payload.push_back('\n');
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleLog(Repo* repo, git_config* cfg, const git_oid* head_target, const std::string& branch,
               const std::string& workdir, const std::vector<std::string>& args, size_t start,
               bool tty, const std::string& req_id, std::string& out) {
  bool oneline = false;
  bool format_hash_subject = false;
  bool ends_with_newline = true;
  int max_count = -1;
  int decorate_opt = -1;  // -1 = auto, 0 = no, 1 = yes
  bool saw_head = false;
  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--oneline") {
      oneline = true;
    } else if (a == "--format=%h %s" || a == "--pretty=%h %s" || a == "--pretty=format:%h %s") {
      format_hash_subject = true;
      // Unlike `tformat:`, `format:` only separates commits.
      ends_with_newline = !StartsWith(a, "--pretty=format:");
    } else if (a == "--no-decorate") {
      decorate_opt = 0;
    } else if (a == "--decorate" || a == "--decorate=short") {
      decorate_opt = 1;
    } else if (a == "--decorate=auto") {
      decorate_opt = -1;
    } else if ((a == "-n" || a == "--max-count") && i + 1 < args.size()) {
      int n = 0;
      if (!ParseNonNegInt(args[i + 1], n) || n <= 0) return false;
      max_count = n;
      ++i;
    } else if (StartsWith(a, "--max-count=")) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(12), n) || n <= 0) return false;
      max_count = n;
    } else if (StartsWith(a, "-n") && a.size() > 2) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(2), n) || n <= 0) return false;
      max_count = n;
    } else if (a.size() > 1 && a[0] == '-' && a[1] >= '0' && a[1] <= '9') {
      int n = 0;
      if (!ParseNonNegInt(a.substr(1), n) || n <= 0) return false;
      max_count = n;
    } else if (a == "HEAD" && !saw_head) {
      saw_head = true;
    } else {
      return false;
    }
  }
  if (oneline == format_hash_subject) return false;
  if (format_hash_subject && decorate_opt == 1) return false;
  if (max_count <= 0 || max_count > 200) return false;
  if (!head_target) return false;

  if (!HasPlainConfig(ReadOutputSettings(cfg), PlainDomain::kLog, tty)) return false;

  bool decorate = format_hash_subject ? false : (decorate_opt == -1 ? tty : decorate_opt == 1);
  bool color = oneline && tty;

  git_revwalk* walk = nullptr;
  if (git_revwalk_new(&walk, repo->repo()) != 0) return false;
  ON_SCOPE_EXIT(=) { git_revwalk_free(walk); };
  if (git_revwalk_push(walk, head_target) != 0) return false;

  git_odb* odb = nullptr;
  if (git_repository_odb(&odb, repo->repo()) != 0) odb = nullptr;
  ON_SCOPE_EXIT(=) {
    if (odb) git_odb_free(odb);
  };

  struct LogEntry {
    std::string hex;
    std::string short_oid;
    std::string summary;
  };
  unsigned width = AbbrevWidth(repo->repo(), cfg);
  std::vector<LogEntry> entries;
  entries.reserve(static_cast<size_t>(max_count));
  std::unordered_set<std::string> wanted;
  git_oid oid;
  while (static_cast<int>(entries.size()) < max_count && git_revwalk_next(&oid, walk) == 0) {
    git_commit* commit = nullptr;
    if (git_commit_lookup(&commit, repo->repo(), &oid) != 0) continue;
    std::string summary = CommitSubject(git_commit_message(commit));
    git_commit_free(commit);
    std::string hex(git_oid_tostr_s(&oid));
    wanted.insert(hex);
    entries.push_back({std::move(hex), ShortOid(odb, oid, width), std::move(summary)});
  }

  std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> decos;
  if (decorate && !entries.empty()) {
    git_reference_iterator* iter = nullptr;
    if (git_reference_iterator_new(&iter, repo->repo()) == 0) {
      ON_SCOPE_EXIT(=) { git_reference_iterator_free(iter); };
      git_reference* ref = nullptr;
      while (git_reference_next(&ref, iter) == 0) {
        ON_SCOPE_EXIT(=) { git_reference_free(ref); };
        const char* name = git_reference_name(ref);
        git_reference* resolved = nullptr;
        if (git_reference_type(ref) == GIT_REFERENCE_SYMBOLIC &&
            git_reference_resolve(&resolved, ref) != 0) {
          continue;
        }
        ON_SCOPE_EXIT(=) { git_reference_free(resolved); };
        const git_oid* target = git_reference_target(resolved ? resolved : ref);
        if (!name || !target) continue;
        auto match_target = [&](const git_oid* commit_oid) {
          std::string hex(git_oid_tostr_s(commit_oid));
          if (!wanted.count(hex)) return;
          if (std::strncmp(name, "refs/heads/", 11) == 0) {
            if (branch != name + 11) decos[hex].emplace_back(name, name + 11);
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

  std::string payload;
  for (size_t i = 0; i != entries.size(); ++i) {
    if (color) {
      payload.append(kYellow);
      payload.append(entries[i].short_oid);
      payload.append(kReset);
    } else {
      payload.append(entries[i].short_oid);
    }
    std::vector<std::string> parts;
    if (decorate && i == 0) {
      parts.push_back(branch.empty() ? "HEAD" : ("HEAD -> " + branch));
    }
    auto it = decos.find(entries[i].hex);
    if (it != decos.end()) {
      auto& list = it->second;
      std::sort(list.rbegin(), list.rend());
      for (const auto& kv : list) parts.push_back(kv.second);
    }
    if (!parts.empty()) {
      payload.push_back(' ');
      if (color) {
        payload.append(kYellow);
        payload.push_back('(');
        payload.append(kReset);
        for (size_t j = 0; j != parts.size(); ++j) {
          if (j) {
            payload.append(kYellow);
            payload.append(", ");
            payload.append(kReset);
          }
          const std::string& p = parts[j];
          if (StartsWith(p, "HEAD -> ")) {
            payload.append(kBoldCyan);
            payload.append("HEAD -> ");
            payload.append(kBoldGreen);
            payload.append(p.substr(8));
            payload.append(kReset);
          } else if (p == "HEAD") {
            payload.append(kBoldCyan);
            payload.append("HEAD");
            payload.append(kReset);
          } else if (StartsWith(p, "tag: ")) {
            payload.append(kBoldYellow);
            payload.append(p);
            payload.append(kReset);
          } else if (p.find('/') != std::string::npos) {
            payload.append(kBoldRed);
            payload.append(p);
            payload.append(kReset);
          } else {
            payload.append(kBoldGreen);
            payload.append(p);
            payload.append(kReset);
          }
        }
        payload.append(kYellow);
        payload.push_back(')');
        payload.append(kReset);
      } else {
        payload.push_back('(');
        for (size_t j = 0; j != parts.size(); ++j) {
          if (j) payload.append(", ");
          payload.append(parts[j]);
        }
        payload.push_back(')');
      }
    }
    payload.push_back(' ');
    payload.append(entries[i].summary);
    payload.push_back('\n');
  }
  if (!ends_with_newline && !payload.empty()) payload.pop_back();
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleStatus(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
                  git_reference* head, const git_oid* head_target, const std::string& branch,
                  const std::string& workdir, const std::string& target_dir,
                  const std::string& cwd_rel, const std::vector<std::string>& args, size_t start,
                  bool is_alias_s, bool tty, bool english, bool allow_nul,
                  const std::string& req_id, std::string& out, RepoHints& hints_out,
                  bool& hints_ready) {
  enum class Format { kLong, kShort, kV1, kV2 };
  enum class Untracked { kNormal, kAll, kNo };
  enum class IgnoreSub { kNone, kDirty, kAll };

  Format fmt = Format::kLong;
  bool show_branch = false;
  bool nul = false;
  Untracked untracked_mode = Untracked::kNormal;
  IgnoreSub ignore_sub = IgnoreSub::kNone;
  std::vector<std::string> raw_pathspecs;
  bool has_pathspecs = false;

  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--") {
      has_pathspecs = true;
      for (size_t j = i + 1; j < args.size(); ++j) raw_pathspecs.push_back(args[j]);
      break;
    }
    Format chosen = Format::kLong;
    bool set_fmt = false;
    if (a == "-s" || a == "--short") {
      chosen = Format::kShort;
      set_fmt = true;
    } else if (a == "-sb" || a == "-bs") {
      chosen = Format::kShort;
      show_branch = true;
      set_fmt = true;
    } else if (a == "--porcelain" || a == "--porcelain=v1" || a == "--porcelain=1") {
      chosen = Format::kV1;
      set_fmt = true;
    } else if (a == "--porcelain=v2" || a == "--porcelain=2") {
      chosen = Format::kV2;
      set_fmt = true;
    } else if (a == "-b" || a == "--branch") {
      show_branch = true;
    } else if (a == "-z") {
      nul = true;
    } else if (a == "-uno" || a == "--untracked-files=no") {
      untracked_mode = Untracked::kNo;
    } else if (a == "-unormal" || a == "--untracked-files=normal") {
      untracked_mode = Untracked::kNormal;
    } else if (a == "-u" || a == "-uall" || a == "--untracked-files" ||
               a == "--untracked-files=all") {
      untracked_mode = Untracked::kAll;
    } else if (a == "--ignore-submodules=dirty") {
      ignore_sub = IgnoreSub::kDirty;
    } else if (a == "--ignore-submodules=all" || a == "--ignore-submodules") {
      ignore_sub = IgnoreSub::kAll;
    } else if (a == "--ignore-submodules=none") {
      ignore_sub = IgnoreSub::kNone;
    } else {
      return false;
    }
    if (set_fmt) {
      if (fmt != Format::kLong && fmt != chosen) return false;
      fmt = chosen;
    }
  }
  if (nul && !allow_nul) return false;
  if (nul && fmt == Format::kLong) fmt = Format::kV1;
  if (has_pathspecs && (fmt != Format::kShort && fmt != Format::kV1)) return false;
  if (has_pathspecs && raw_pathspecs.empty()) return false;
  if (fmt == Format::kLong && !english) return false;

  std::vector<std::string> pathspecs;
  if (has_pathspecs && !ResolveStatusPathspecs(raw_pathspecs, target_dir, workdir, pathspecs)) {
    return false;
  }

  bool scan_subs = FileExists(workdir + "/.gitmodules");
  bool want_untracked = untracked_mode != Untracked::kNo;
  IndexStats stats =
      repo->GetIndexStats(head_target, cfg, true, true, want_untracked, scan_subs);
  std::vector<SubmoduleResult> subs;
  if (scan_subs) {
    subs = ScanSubmodules(opts, cache, repo, workdir, true, true, false, false, false,
                          want_untracked);
  }
  hints_out = ComputeHints(cfg, workdir, subs);
  hints_ready = true;

  if (is_alias_s && !HasSetting(hints_out.settings, "alias.s", "status")) return false;
  bool color = tty && fmt != Format::kV1 && fmt != Format::kV2 && !nul;
  if (!HasPlainConfig(hints_out.settings, PlainDomain::kStatus, color)) return false;

  std::string action = RepoState(repo->repo());
  if (stats.num_conflicted > 0 || !action.empty()) return false;
  if (stats.num_staged_new > 0 && stats.num_staged_deleted > 0) return false;
  if (fmt == Format::kLong) {
    int sparse = 0;
    if (git_config_get_bool(&sparse, cfg, "core.sparsecheckout") == 0 && sparse) return false;
    const char* gitdir = git_repository_path(repo->repo());
    if (gitdir && FileExists(std::string(gitdir) + "info/sparse-checkout")) return false;
  }

  std::map<std::string, PathStatus> tracked;
  std::vector<std::string> untracked;
  for (const FileChange& c : stats.changes) {
    if (c.code[0] == 'S') {
      tracked[c.path].x = c.code[1];
    } else if (c.code[0] == 'U') {
      tracked[c.path].y = c.code[1];
    } else if (c.code[0] == '?') {
      untracked.push_back(c.path);
    } else {
      return false;
    }
  }

  if (untracked_mode == Untracked::kAll) {
    for (const std::string& u : untracked) {
      if (!u.empty() && u.back() == '/') return false;
    }
  }
  if (has_pathspecs && untracked_mode != Untracked::kNo) {
    for (const std::string& u : untracked) {
      if (u.empty() || u.back() != '/') continue;
      for (const std::string& spec : pathspecs) {
        if (StartsWith(spec, u.c_str())) return false;
      }
    }
  }

  bool dirty_submodule = false;
  if (ignore_sub != IgnoreSub::kAll) {
    for (const SubmoduleResult& s : subs) {
      if (s.nested || s.state == '-') continue;
      bool new_commits = (s.state == '+');
      bool mod_content =
          (ignore_sub == IgnoreSub::kNone) && (s.staged || s.unstaged || s.conflicted);
      bool untr_content =
          (ignore_sub == IgnoreSub::kNone) && untracked_mode != Untracked::kNo && s.untracked > 0;
      if (!new_commits && !mod_content && !untr_content) continue;
      PathStatus& ps = tracked[s.path];
      if (ps.y == ' ') {
        if (new_commits || fmt == Format::kV1 || fmt == Format::kV2 || fmt == Format::kLong) {
          ps.y = 'M';
        } else if (mod_content) {
          ps.y = 'm';
        } else {
          ps.y = '?';
        }
      }
      if (mod_content || untr_content) dirty_submodule = true;
      std::string detail;
      if (new_commits) detail += "new commits";
      if (mod_content) {
        if (!detail.empty()) detail += ", ";
        detail += "modified content";
      }
      if (untr_content) {
        if (!detail.empty()) detail += ", ";
        detail += "untracked content";
      }
      ps.submodule_detail = " (" + detail + ")";
      ps.new_commits = new_commits;
      ps.modified_content = mod_content;
      ps.untracked_content = untr_content;
    }
  }

  if (fmt == Format::kV2 && !DescribeV2Entries(repo, head_target, workdir, tracked)) return false;
  if (fmt == Format::kLong && untracked_mode == Untracked::kNo && !tracked.empty()) return false;

  if (!nul) {
    for (const auto& kv : tracked) {
      if (!IsPlainAsciiPath(kv.first)) return false;
    }
    if (untracked_mode != Untracked::kNo) {
      for (const std::string& u : untracked) {
        if (!IsPlainAsciiPath(u)) return false;
      }
    }
  }

  // Upstream & ahead/behind only needed for long format or -b / --branch.
  std::string commit = head_target ? git_oid_tostr_s(head_target) : "";
  std::string remote_name, remote_branch;
  size_t ahead = 0, behind = 0;
  bool need_branch_info = (fmt == Format::kLong) || show_branch;
  if (need_branch_info) {
    RemotePtr remote = GetRemote(repo->repo(), head);
    if (remote) {
      remote_name = remote->name;
      remote_branch = remote->branch;
      if (remote->ref && head_target) {
        const git_oid* rtarget = git_reference_target(remote->ref);
        if (rtarget) {
          bool shallow = git_repository_is_shallow(repo->repo()) != 0;
          ahead = repo->CountCommits(*rtarget, *head_target, shallow);
          behind = repo->CountCommits(*head_target, *rtarget, shallow);
        } else {
          const char* rname = git_reference_name(remote->ref);
          ahead = CountRange(repo->repo(), std::string(rname) + "..HEAD");
          behind = CountRange(repo->repo(), std::string("HEAD..") + rname);
        }
      }
    } else if (!branch.empty() && HasBranchConfig(cfg, branch)) {
      return false;  // Upstream is gone; Git prints an extra status line.
    }
  }

  if (fmt != Format::kLong) {
    std::string payload;
    char term = nul ? '\0' : '\n';
    std::string rel = (fmt == Format::kV1 || nul) ? "" : cwd_rel;
    if (show_branch) {
      if (fmt == Format::kV2) {
        payload.append("# branch.oid ");
        payload.append(commit.empty() ? "(initial)" : commit);
        payload.push_back(term);
        payload.append("# branch.head ");
        payload.append(branch.empty() ? "(detached)" : branch);
        payload.push_back(term);
        if (!remote_name.empty() && !remote_branch.empty()) {
          std::string up =
              remote_name == "." ? remote_branch : (remote_name + "/" + remote_branch);
          payload.append("# branch.upstream ");
          payload.append(up);
          payload.push_back(term);
          payload.append("# branch.ab +");
          payload.append(std::to_string(ahead));
          payload.append(" -");
          payload.append(std::to_string(behind));
          payload.push_back(term);
        }
      } else {
        payload.append(FormatShortBranchHeader(branch, commit, remote_name, remote_branch, ahead,
                                               behind, color));
        payload.push_back(term);
      }
    }
    auto show = [&](const std::string& p) {
      if (nul) return p;
      return QuoteIfNeeded(ToDisplayPath(rel, p), fmt != Format::kV2);
    };
    for (const auto& kv : tracked) {
      if (has_pathspecs && !MatchesPathspecs(kv.first, pathspecs)) continue;
      const PathStatus& ps = kv.second;
      if (fmt == Format::kV2) {
        payload.append(ps.v2);
        payload.append(show(kv.first));
        payload.push_back(term);
        continue;
      }
      if (color) {
        if (ps.x != ' ') {
          payload.append(kGreen);
          payload.push_back(ps.x);
          payload.append(kReset);
        } else {
          payload.push_back(' ');
        }
        if (ps.y != ' ') {
          payload.append(kRed);
          payload.push_back(ps.y);
          payload.append(kReset);
        } else {
          payload.push_back(' ');
        }
      } else {
        payload.push_back(ps.x);
        payload.push_back(ps.y);
      }
      payload.push_back(' ');
      payload.append(show(kv.first));
      payload.push_back(term);
    }
    if (untracked_mode != Untracked::kNo) {
      for (const std::string& u : untracked) {
        if (has_pathspecs && !MatchesPathspecs(u, pathspecs)) continue;
        if (fmt == Format::kV2) {
          payload.append("? ");
        } else if (color) {
          payload.append(kRed);
          payload.append("??");
          payload.append(kReset);
          payload.push_back(' ');
        } else {
          payload.append("?? ");
        }
        payload.append(show(u));
        payload.push_back(term);
      }
    }
    ReplyDone(req_id, 0, payload, out);
    return true;
  }

  // Long format.
  std::string payload;
  if (!branch.empty()) {
    payload.append("On branch ");
    payload.append(branch);
    payload.push_back('\n');
  } else if (head_target) {
    std::string exact_tag = repo->GetTagName(head_target).get();
    if (!CheckedOutTag(repo->repo(), commit, exact_tag)) return false;
    if (color) payload.append(kRed);
    payload.append("HEAD detached at ");
    if (color) payload.append(kReset);
    payload.append(exact_tag);
    payload.push_back('\n');
  } else {
    return false;
  }

  bool has_header_spacer = false;
  if (!remote_name.empty() && !remote_branch.empty() && !commit.empty()) {
    has_header_spacer = true;
    std::string up = remote_name == "." ? remote_branch : (remote_name + "/" + remote_branch);
    if (ahead == 0 && behind == 0) {
      payload.append("Your branch is up to date with '" + up + "'.\n");
    } else if (ahead > 0 && behind == 0) {
      payload.append("Your branch is ahead of '" + up + "' by " + std::to_string(ahead) +
                     (ahead == 1 ? " commit.\n" : " commits.\n"));
      payload.append("  (use \"git push\" to publish your local commits)\n");
    } else if (ahead == 0 && behind > 0) {
      payload.append("Your branch is behind '" + up + "' by " + std::to_string(behind) +
                     (behind == 1 ? " commit" : " commits") + ", and can be fast-forwarded.\n");
      payload.append("  (use \"git pull\" to update your local branch)\n");
    } else {
      payload.append("Your branch and '" + up + "' have diverged,\n");
      payload.append("and have " + std::to_string(ahead) + " and " + std::to_string(behind) +
                     " different commits each, respectively.\n");
      payload.append("  (use \"git pull\" if you want to integrate the remote branch with yours)\n");
    }
  }
  if (commit.empty()) {
    payload.append("\nNo commits yet\n");
    has_header_spacer = true;
  }

  std::vector<std::pair<char, std::string>> staged_list;
  struct UnstagedItem {
    char code;
    std::string path;
    std::string detail;
  };
  std::vector<UnstagedItem> unstaged_list;
  bool any_unstaged_deleted = false;
  for (const auto& kv : tracked) {
    if (kv.second.x != ' ') staged_list.emplace_back(kv.second.x, kv.first);
    if (kv.second.y != ' ') {
      if (kv.second.y == 'D') any_unstaged_deleted = true;
      unstaged_list.push_back({kv.second.y, kv.first, kv.second.submodule_detail});
    }
  }

  bool printed_section = false;
  if (!staged_list.empty()) {
    if (has_header_spacer || printed_section) payload.push_back('\n');
    printed_section = true;
    payload.append("Changes to be committed:\n");
    payload.append(commit.empty()
                       ? "  (use \"git rm --cached <file>...\" to unstage)\n"
                       : "  (use \"git restore --staged <file>...\" to unstage)\n");
    for (const auto& item : staged_list) {
      std::string shown = QuoteIfNeeded(ToDisplayPath(cwd_rel, item.second), false);
      payload.push_back('\t');
      if (color) payload.append(kGreen);
      payload.append(StatusLabel(item.first));
      payload.append(shown);
      if (color) payload.append(kReset);
      payload.push_back('\n');
    }
  }
  if (!unstaged_list.empty()) {
    if (has_header_spacer || printed_section) payload.push_back('\n');
    printed_section = true;
    payload.append("Changes not staged for commit:\n");
    payload.append(any_unstaged_deleted
                       ? "  (use \"git add/rm <file>...\" to update what will be committed)\n"
                       : "  (use \"git add <file>...\" to update what will be committed)\n");
    payload.append("  (use \"git restore <file>...\" to discard changes in working directory)\n");
    if (dirty_submodule) {
      payload.append(
          "  (commit or discard the untracked or modified content in submodules)\n");
    }
    for (const UnstagedItem& item : unstaged_list) {
      std::string shown = QuoteIfNeeded(ToDisplayPath(cwd_rel, item.path), false);
      payload.push_back('\t');
      if (color) payload.append(kRed);
      payload.append(StatusLabel(item.code));
      payload.append(shown);
      payload.append(item.detail);
      if (color) payload.append(kReset);
      payload.push_back('\n');
    }
  }
  if (untracked_mode != Untracked::kNo && !untracked.empty()) {
    if (has_header_spacer || printed_section) payload.push_back('\n');
    printed_section = true;
    payload.append("Untracked files:\n");
    payload.append("  (use \"git add <file>...\" to include in what will be committed)\n");
    for (const std::string& u : untracked) {
      std::string shown = QuoteIfNeeded(ToDisplayPath(cwd_rel, u), false);
      payload.push_back('\t');
      if (color) payload.append(kRed);
      payload.append(shown);
      if (color) payload.append(kReset);
      payload.push_back('\n');
    }
  }

  if (staged_list.empty()) {
    if (printed_section) {
      payload.push_back('\n');
      if (!unstaged_list.empty()) {
        payload.append("no changes added to commit (use \"git add\" and/or \"git commit -a\")\n");
      } else {
        payload.append(
            "nothing added to commit but untracked files present (use \"git add\" to track)\n");
      }
    } else if (untracked_mode == Untracked::kNo) {
      if (has_header_spacer) payload.push_back('\n');
      payload.append("nothing to commit (use -u to show untracked files)\n");
    } else {
      if (has_header_spacer) payload.push_back('\n');
      payload.append("nothing to commit, working tree clean\n");
    }
  } else {
    payload.push_back('\n');
  }

  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HasPlainDiffRenderConfig(git_config* cfg) {
  struct State {
    bool ok = true;
  } st;
  auto cb = [](const git_config_entry* entry, void* payload) -> int {
    auto* s = static_cast<State*>(payload);
    if (!entry || !entry->name) return 0;
    std::string key = ToLowerAscii(entry->name);
    std::string val = entry->value ? ToLowerAscii(entry->value) : "";
    if (StartsWith(key, "diff.")) {
      // Allow per-driver keys `diff.<driver>.<opt>` (e.g. Git for Windows's
      // `diff.astextplain.textconv`); per-file gitattributes reject any file using a driver.
      if (key.find('.', 5) == std::string::npos) s->ok = false;
    } else if (key == "color.diff") {
      if (val != "auto" && val != "true") s->ok = false;
    } else if (StartsWith(key, "color.diff.")) {
      s->ok = false;
    } else if (key == "core.whitespace") {
      if (!val.empty()) s->ok = false;
    } else if (key == "core.quotepath") {
      if (val == "false" || val == "0" || val == "no" || val == "off") s->ok = false;
    }
    return s->ok ? 0 : GIT_EUSER;
  };
  int rc = git_config_foreach_match(
      cfg, "^(diff\\.|color\\.diff(\\.|$)|core\\.(whitespace|quotepath)$)", cb, &st);
  return st.ok && (rc == 0 || rc == GIT_EUSER);
}

enum class DiffOutMode { kPatch, kStat, kNumstat, kShortstat };

using ObjectPtr = std::unique_ptr<git_object, decltype(&git_object_free)>;
using TreePtr = std::unique_ptr<git_tree, decltype(&git_tree_free)>;
using CommitPtr = std::unique_ptr<git_commit, decltype(&git_commit_free)>;

enum class RevKind {
  kNone,    // Not a revision, so it can be a path.
  kObject,
  kUnsure,  // Git has to decide.
};

// Resolves HEAD, full ref names, unambiguous short names and object IDs, followed by any number of
// ~N and ^N. Names with several meanings are unsure, because Git warns about them.
RevKind ResolveRev(git_repository* repo, const std::string& spec, ObjectPtr& out) {
  size_t end = std::min(spec.find_first_of("~^"), spec.size());
  std::string base = spec.substr(0, end);
  for (size_t i = end; i != spec.size(); ++i) {
    bool digit = spec[i] >= '0' && spec[i] <= '9';
    if (!digit && spec[i] != '~' && spec[i] != '^') return RevKind::kUnsure;
  }
  if (base == "@") base = "HEAD";
  if (base.empty()) return RevKind::kUnsure;
  for (unsigned char c : base) {
    if (std::isalnum(c) || std::strchr("._-/+#", c)) continue;
    return std::strchr("@{:", c) ? RevKind::kUnsure : RevKind::kNone;
  }
  if (base[0] == '-') return RevKind::kUnsure;
  if (base[0] == '.' || base[0] == '/' || base.find("..") != std::string::npos) {
    return RevKind::kNone;
  }

  git_object* found = nullptr;
  size_t num_refs = 0;
  for (const char* format : {"", "refs/", "refs/tags/", "refs/heads/", "refs/remotes/", "/HEAD"}) {
    std::string name = *format == '/' ? "refs/remotes/" + base + format : format + base;
    git_reference* ref = nullptr;
    if (git_reference_lookup(&ref, repo, name.c_str()) != 0) continue;
    ON_SCOPE_EXIT(=) { git_reference_free(ref); };
    git_reference* resolved = nullptr;
    if (git_reference_resolve(&resolved, ref) != 0) return RevKind::kUnsure;
    ON_SCOPE_EXIT(=) { git_reference_free(resolved); };
    if (++num_refs > 1) break;
    if (git_object_lookup(&found, repo, git_reference_target(resolved), GIT_OBJECT_ANY) != 0) {
      return RevKind::kUnsure;
    }
  }
  ObjectPtr object(found, git_object_free);
  if (num_refs > 1) return RevKind::kUnsure;

  bool hex = base.size() >= 4 && base.size() <= GIT_OID_HEXSZ &&
             std::all_of(base.begin(), base.end(), [](unsigned char c) { return std::isxdigit(c); });
  if (hex) {
    git_oid id;
    if (git_oid_fromstrn(&id, base.c_str(), base.size()) != 0) return RevKind::kUnsure;
    int error = git_object_lookup_prefix(&found, repo, &id, base.size(), GIT_OBJECT_ANY);
    if (error == 0) {
      ObjectPtr by_id(found, git_object_free);
      if (object) return RevKind::kUnsure;
      object = std::move(by_id);
    } else if (error != GIT_ENOTFOUND) {
      return RevKind::kUnsure;
    }
  }
  if (!object) return RevKind::kNone;

  if (end != spec.size()) {
    git_object* peeled = nullptr;
    if (git_object_peel(&peeled, object.get(), GIT_OBJECT_COMMIT) != 0) return RevKind::kUnsure;
    CommitPtr commit(reinterpret_cast<git_commit*>(peeled), git_commit_free);
    auto parent = [&](unsigned n) {
      git_commit* p = nullptr;
      if (git_commit_parent(&p, commit.get(), n) != 0) return false;
      commit.reset(p);
      return true;
    };
    for (size_t i = end; i != spec.size();) {
      char op = spec[i++];
      size_t digits = i;
      while (i != spec.size() && spec[i] >= '0' && spec[i] <= '9') ++i;
      int n = 1;
      if (i != digits && !ParseNonNegInt(spec.substr(digits, i - digits), n)) {
        return RevKind::kUnsure;
      }
      if (op == '^') {
        if (n > 0 && !parent(n - 1)) return RevKind::kUnsure;
      } else {
        while (n-- > 0) {
          if (!parent(0)) return RevKind::kUnsure;
        }
      }
    }
    object.reset(reinterpret_cast<git_object*>(commit.release()));
  }
  out = std::move(object);
  return RevKind::kObject;
}

// libgit2 doesn't apply replacement objects and grafts.
bool ReplacesObjects(git_repository* repo) {
  git_reference_iterator* iter = nullptr;
  if (git_reference_iterator_glob_new(&iter, repo, "refs/replace/*") != 0) return true;
  ON_SCOPE_EXIT(=) { git_reference_iterator_free(iter); };
  const char* name = nullptr;
  return git_reference_next_name(&name, iter) != GIT_ITEROVER ||
         FileExists(git_repository_commondir(repo) + std::string("info/grafts"));
}

bool NamesFile(const std::string& target_dir, const std::string& arg) {
  Stat st;
  std::string norm = NormalizeSlashes(arg);
  return PathStat(IsAbsolutePath(norm) ? norm : target_dir + "/" + norm, st);
}

struct TreePair {
  TreePtr old_tree{nullptr, git_tree_free};  // Null for a root commit.
  TreePtr new_tree{nullptr, git_tree_free};
};

bool PeelToTree(const git_object* object, TreePtr& out) {
  git_object* tree = nullptr;
  if (git_object_peel(&tree, object, GIT_OBJECT_TREE) != 0) return false;
  out.reset(reinterpret_cast<git_tree*>(tree));
  return true;
}

// Finds the two sides of `git diff A B`, `A..B` and `A...B`. Without them, sets `trees` to null
// pointers. `num_revs` is the number of arguments that aren't paths.
void ParseDiffRange(git_repository* repo, const std::string& target_dir,
                    const std::vector<std::string>& args, bool has_dashdash, TreePair& trees,
                    size_t& num_revs) {
  std::vector<ObjectPtr> ends;
  bool range = false;
  size_t i = 0;
  for (; i != args.size(); ++i) {
    const std::string& a = args[i];
    size_t dots = a.find("..");
    ObjectPtr object(nullptr, git_object_free);
    if (dots == std::string::npos) {
      RevKind kind = ResolveRev(repo, a, object);
      if (kind == RevKind::kUnsure) return;
      if (kind == RevKind::kNone) break;
      if (range) return;
      ends.push_back(std::move(object));
    } else {
      if (a == ".." || StartsWith(a, "../") || a.find("/..") != std::string::npos) break;
      if (!ends.empty()) return;
      bool symmetric = a.compare(dots, 3, "...") == 0;
      std::string left = a.substr(0, dots);
      std::string right = a.substr(dots + (symmetric ? 3 : 2));
      for (const std::string& side : {left, right}) {
        if (ResolveRev(repo, side.empty() ? "HEAD" : side, object) != RevKind::kObject) return;
        ends.push_back(std::move(object));
      }
      if (symmetric) {
        git_oid ids[2];
        for (int j = 0; j != 2; ++j) {
          git_object* commit = nullptr;
          if (git_object_peel(&commit, ends[j].get(), GIT_OBJECT_COMMIT) != 0) return;
          git_oid_cpy(&ids[j], git_object_id(commit));
          git_object_free(commit);
        }
        git_oidarray bases = {};
        if (git_merge_bases(&bases, repo, &ids[0], &ids[1]) != 0) return;
        ON_SCOPE_EXIT(&) { git_oidarray_dispose(&bases); };
        git_object* base = nullptr;
        // Git warns if there are several.
        if (bases.count != 1 ||
            git_object_lookup(&base, repo, &bases.ids[0], GIT_OBJECT_COMMIT) != 0) {
          return;
        }
        ends[0].reset(base);
      }
      range = true;
    }
    if (!has_dashdash && NamesFile(target_dir, a)) return;  // Ambiguous
  }
  if (ends.size() != 2) return;
  for (size_t j = i; j != args.size(); ++j) {
    ObjectPtr object(nullptr, git_object_free);
    if (args[j].find('^') != std::string::npos || !NamesFile(target_dir, args[j]) ||
        ResolveRev(repo, args[j], object) != RevKind::kNone) {
      return;
    }
  }
  TreePair res;
  if (!PeelToTree(ends[0].get(), res.old_tree) || !PeelToTree(ends[1].get(), res.new_tree)) return;
  trees = std::move(res);
  num_revs = i;
}

struct TreeChange {
  char status;  // A, D, M or T
  git_oid old_id;
  git_oid new_id;
  git_filemode_t old_mode;
  git_filemode_t new_mode;
};

using TreeChanges = std::map<std::string, TreeChange>;

// Collects the differences between two trees, where null is an empty one. Skips equal subtrees.
// Stops and returns false when `accept` rejects one.
bool CompareTrees(git_repository* repo, const git_tree* a, const git_tree* b,
                  const std::string& prefix, const std::vector<std::string>& pathspecs,
                  const std::function<bool(const std::string&, const TreeChange&)>& accept,
                  TreeChanges& out) {
  size_t na = a ? git_tree_entrycount(a) : 0;
  size_t nb = b ? git_tree_entrycount(b) : 0;
  for (size_t i = 0, j = 0; i != na || j != nb;) {
    const git_tree_entry* ea = i != na ? git_tree_entry_byindex(a, i) : nullptr;
    const git_tree_entry* eb = j != nb ? git_tree_entry_byindex(b, j) : nullptr;
    if (ea && eb) {
      int order = git_tree_entry_cmp(ea, eb);
      if (order < 0) eb = nullptr;
      if (order > 0) ea = nullptr;
    }
    if (ea) ++i;
    if (eb) ++j;
    git_filemode_t old_mode = ea ? git_tree_entry_filemode(ea) : GIT_FILEMODE_UNREADABLE;
    git_filemode_t new_mode = eb ? git_tree_entry_filemode(eb) : GIT_FILEMODE_UNREADABLE;
    if (ea && eb && old_mode == new_mode &&
        git_oid_equal(git_tree_entry_id(ea), git_tree_entry_id(eb))) {
      continue;
    }
    std::string path = prefix + git_tree_entry_name(ea ? ea : eb);
    bool is_dir = (ea ? old_mode : new_mode) == GIT_FILEMODE_TREE;
    if (!pathspecs.empty() && !MatchesPathspecs(path, pathspecs)) {
      std::string dir = path + "/";
      bool above = is_dir && std::any_of(pathspecs.begin(), pathspecs.end(), [&](const auto& spec) {
        return StartsWith(spec, dir.c_str());
      });
      if (!above) continue;
    }
    if (is_dir) {
      git_tree* ta = nullptr;
      git_tree* tb = nullptr;
      ON_SCOPE_EXIT(&) {
        git_tree_free(ta);
        git_tree_free(tb);
      };
      if (ea && git_tree_lookup(&ta, repo, git_tree_entry_id(ea)) != 0) return false;
      if (eb && git_tree_lookup(&tb, repo, git_tree_entry_id(eb)) != 0) return false;
      if (!CompareTrees(repo, ta, tb, path + "/", pathspecs, accept, out)) return false;
      continue;
    }
    TreeChange c = {};
    c.status = !ea ? 'A' : !eb ? 'D' : (old_mode ^ new_mode) & 0170000 ? 'T' : 'M';
    if (ea) git_oid_cpy(&c.old_id, git_tree_entry_id(ea));
    if (eb) git_oid_cpy(&c.new_id, git_tree_entry_id(eb));
    c.old_mode = old_mode;
    c.new_mode = new_mode;
    if (!accept(path, c)) return false;
    out.emplace(std::move(path), c);
  }
  return true;
}

// Finds out whether Git could show a deleted and an added file as a rename. It doesn't compare files
// when one is more than twice as large as the other.
class RenameCheck {
 public:
  explicit RenameCheck(git_odb* odb) : odb_(odb) {}

  // Returns true if there may be a rename among the changes so far.
  bool Add(const TreeChange& c) {
    if (c.status != 'A' && c.status != 'D') return false;
    bool add = c.status == 'A';
    (add ? any_added_ : any_deleted_) = true;
    pending_.push_back({add, (add ? c.new_mode : c.old_mode) == GIT_FILEMODE_COMMIT,
                        add ? c.new_id : c.old_id});
    if (!any_added_ || !any_deleted_) return false;  // Sizes don't matter yet.
    for (const File& file : pending_) {
      size_t size;
      git_object_t type;
      if (file.is_sub || deleted_.size() > 200 || added_.size() > 200 ||
          git_odb_read_header(&size, &type, odb_, &file.id) != 0) {
        return true;
      }
      for (size_t other : file.added ? deleted_ : added_) {
        if (std::min(size, other) * 2 >= std::max(size, other)) return true;
      }
      (file.added ? added_ : deleted_).push_back(size);
    }
    pending_.clear();
    return false;
  }

 private:
  struct File {
    bool added;
    bool is_sub;
    git_oid id;
  };

  git_odb* odb_;
  bool any_added_ = false;
  bool any_deleted_ = false;
  std::vector<File> pending_;  // Files whose size is still unknown.
  std::vector<size_t> added_;
  std::vector<size_t> deleted_;
};

struct DiffSubEntry {
  const SubmoduleResult* sub = nullptr;
  bool new_commits = false;
  bool dirty_content = false;
  const TreeChange* change = nullptr;  // Set for a submodule that differs between two trees.
};

std::string FormatOctalMode(uint16_t mode) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%06o", static_cast<unsigned>(mode));
  return std::string(buf);
}

size_t DecimalDigits(size_t n) {
  size_t d = 1;
  while (n >= 10) {
    n /= 10;
    ++d;
  }
  return d;
}

std::string FormatStatSummary(size_t files, size_t ins, size_t del) {
  std::string s = " " + std::to_string(files) + (files == 1 ? " file changed" : " files changed");
  if (ins > 0 || del == 0) {
    s += ", " + std::to_string(ins) + (ins == 1 ? " insertion(+)" : " insertions(+)");
  }
  if (del > 0 || ins == 0) {
    s += ", " + std::to_string(del) + (del == 1 ? " deletion(-)" : " deletions(-)");
  }
  s.push_back('\n');
  return s;
}

struct StatLayout {
  size_t name_width;
  size_t number_width;
  size_t graph_width;
};

// Divides the line between names and graphs like show_stats() in Git's diff.c.
StatLayout LayOutStat(size_t width, size_t max_name, size_t max_change, size_t number_width,
                      size_t bin_width) {
  width = std::max(width, 16 + 6 + number_width);
  size_t graph = max_change + 4 > bin_width ? max_change : bin_width - 4;
  size_t name = max_name;
  if (name + number_width + 6 + graph > width) {
    size_t share = width * 3 / 8;
    size_t max_graph = share > number_width + 12 ? share - number_width - 6 : 6;
    if (graph > max_graph) graph = max_graph;
    if (name > width - number_width - 6 - graph) {
      name = width - number_width - 6 - graph;
    } else {
      graph = width - number_width - 6 - name;
    }
  }
  return {name, number_width, graph};
}

// Renders plain `git diff` / `git diff --cached` (unified patch, --stat, --numstat, --shortstat)
// directly via libgit2 without spawning `git.exe`. Returns false on any non-plain or edge case so
// the caller falls back to `R` / `F` transparently. With `trees`, compares those instead. `columns`
// is the width of --stat, or 0 if only output that fits in any usual width is known to match.
bool TryRenderDirectDiff(Repo* repo, git_config* cfg, const git_oid* head_target, bool cached,
                         const TreePair* trees, size_t columns, DiffOutMode mode, bool color,
                         bool tty, uint32_t context_lines,
                         uint32_t xdiff_flags, const std::map<std::string, char>& dirty,
                         const std::unordered_map<std::string, DiffSubEntry>& sub_dirty,
                         std::string& payload_out) {
  // Without files to read from the working tree, more are still fast.
  const size_t kMaxDirectDiffFiles = trees ? kMaxTreeDiffFiles : 32;
  constexpr size_t kMaxDirectDiffBytes = 512 * 1024;
  if (dirty.size() > kMaxDirectDiffFiles) return false;
  if (!HasPlainDiffRenderConfig(cfg)) return false;
  // Git ignores the common end of two files only without context, which can change the hunks.
  if (context_lines == 0) return false;

  std::vector<const char*> file_paths;
  file_paths.reserve(dirty.size());
  for (const auto& kv : dirty) {
    if (!IsPlainAsciiPath(kv.first)) return false;
    auto sit = sub_dirty.find(kv.first);
    if (sit != sub_dirty.end()) {
      // Moved submodule commits in patch mode need parent-repo OID abbreviation matching Git.
      if (mode == DiffOutMode::kPatch && sit->second.new_commits && !trees) return false;
      continue;
    }
    const char* attr_names[] = {"diff", "binary", "filter", "whitespace"};
    const char* attr_vals[4] = {};
    if (git_attr_get_many(attr_vals, repo->repo(), 0, kv.first.c_str(), 4, attr_names) != 0) {
      return false;
    }
    if (color && git_attr_value(attr_vals[3]) != GIT_ATTR_VALUE_UNSPECIFIED) return false;
    git_attr_value_t dv = git_attr_value(attr_vals[0]);
    if (dv == GIT_ATTR_VALUE_STRING || dv == GIT_ATTR_VALUE_FALSE) return false;
    if (git_attr_value(attr_vals[1]) == GIT_ATTR_VALUE_TRUE) return false;
    if (!trees && git_attr_value(attr_vals[2]) == GIT_ATTR_VALUE_STRING) return false;
    file_paths.push_back(kv.first.c_str());
  }

  git_diff* diff = nullptr;
  ON_SCOPE_EXIT(&) {
    if (diff) git_diff_free(diff);
  };
  if (!file_paths.empty()) {
    git_index* owned_index = nullptr;
    git_index* index = repo->git_index_ptr();
    if (!index) {
      if (git_repository_index(&owned_index, repo->repo()) != 0) return false;
      index = owned_index;
    }
    ON_SCOPE_EXIT(=) {
      if (owned_index) git_index_free(owned_index);
    };
    StrSort(file_paths.begin(), file_paths.end(), trees || IsCaseSensitive(index));

    git_diff_options dopt = GIT_DIFF_OPTIONS_INIT;
    dopt.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH | GIT_DIFF_INDENT_HEURISTIC | xdiff_flags;
    dopt.context_lines = context_lines;
    dopt.ignore_submodules = GIT_SUBMODULE_IGNORE_ALL;
    dopt.range_start = file_paths.front();
    dopt.range_end = file_paths.back();
    dopt.pathspec.strings = const_cast<char**>(file_paths.data());
    dopt.pathspec.count = file_paths.size();

    if (trees) {
      if (git_diff_tree_to_tree(&diff, repo->repo(), trees->old_tree.get(), trees->new_tree.get(),
                                &dopt) != 0) {
        return false;
      }
    } else if (cached) {
      if (!head_target) return false;
      git_commit* commit = nullptr;
      if (git_commit_lookup(&commit, repo->repo(), head_target) != 0) return false;
      ON_SCOPE_EXIT(=) { git_commit_free(commit); };
      git_tree* tree = nullptr;
      if (git_commit_tree(&tree, commit) != 0) return false;
      ON_SCOPE_EXIT(=) { git_tree_free(tree); };
      if (git_diff_tree_to_index(&diff, repo->repo(), tree, index, &dopt) != 0) return false;
    } else {
      if (git_diff_index_to_workdir(&diff, repo->repo(), index, &dopt) != 0) return false;
    }
  }

  struct Item {
    std::string path;
    bool is_sub = false;
    DiffSubEntry sub;
    size_t delta_idx = 0;
  };
  std::vector<Item> items;
  items.reserve(dirty.size());
  for (const auto& kv : sub_dirty) {
    if (dirty.count(kv.first)) items.push_back({kv.first, true, kv.second, 0});
  }
  if (diff) {
    size_t ndeltas = git_diff_num_deltas(diff);
    for (size_t i = 0; i != ndeltas; ++i) {
      const git_diff_delta* d = git_diff_get_delta(diff, i);
      if (!d) return false;
      const char* p = (d->new_file.path && *d->new_file.path) ? d->new_file.path : d->old_file.path;
      if (!p) return false;
      items.push_back({p, false, {}, i});
    }
  }
  std::sort(items.begin(), items.end(),
            [](const Item& a, const Item& b) { return a.path < b.path; });

  if (mode != DiffOutMode::kPatch) {
    struct StatRow {
      std::string shown;
      size_t ins = 0;
      size_t del = 0;
      bool is_binary = false;
    };
    std::vector<StatRow> rows;
    rows.reserve(items.size());
    size_t total_ins = 0;
    size_t total_del = 0;
    size_t width = columns ? columns : tty ? 60 : 80;

    for (const Item& item : items) {
      std::string shown = QuoteIfNeeded(item.path, false);
      if (item.is_sub) {
        size_t ins = item.sub.new_commits ? 1 : 0;
        size_t del = item.sub.new_commits ? 1 : 0;
        rows.push_back({std::move(shown), ins, del, false});
        total_ins += ins;
        total_del += del;
        continue;
      }
      const git_diff_delta* d = git_diff_get_delta(diff, item.delta_idx);
      if (d->status != GIT_DELTA_MODIFIED && d->status != GIT_DELTA_ADDED &&
          d->status != GIT_DELTA_DELETED) {
        return false;
      }
      if (d->old_file.mode == GIT_FILEMODE_LINK || d->new_file.mode == GIT_FILEMODE_LINK ||
          d->old_file.mode == GIT_FILEMODE_COMMIT || d->new_file.mode == GIT_FILEMODE_COMMIT) {
        return false;
      }
      if (d->status == GIT_DELTA_MODIFIED && d->old_file.mode != d->new_file.mode) return false;

      git_patch* patch = nullptr;
      if (git_patch_from_diff(&patch, diff, item.delta_idx) != 0 || !patch) return false;
      ON_SCOPE_EXIT(=) { git_patch_free(patch); };
      const git_diff_delta* pd = git_patch_get_delta(patch);
      if (pd->flags & GIT_DIFF_FLAG_BINARY) {
        size_t sizes[2] = {};
        if (mode != DiffOutMode::kNumstat) {
          if (!trees) return false;
          git_odb* odb = nullptr;
          if (git_repository_odb(&odb, repo->repo()) != 0) return false;
          ON_SCOPE_EXIT(=) { git_odb_free(odb); };
          const git_oid* ids[2] = {&pd->old_file.id, &pd->new_file.id};
          for (int side = 0; side != 2; ++side) {
            git_object_t type;
            if (!git_oid_is_zero(ids[side]) &&
                git_odb_read_header(&sizes[side], &type, odb, ids[side]) != 0) {
              return false;
            }
          }
        }
        rows.push_back({std::move(shown), sizes[1], sizes[0], true});
        continue;
      }
      size_t ctx = 0, ins = 0, del = 0;
      if (git_patch_line_stats(&ctx, &ins, &del, patch) != 0) return false;
      size_t nhunks = git_patch_num_hunks(patch);
      if (d->status == GIT_DELTA_MODIFIED && nhunks == 0 && ins == 0 && del == 0) continue;
      // Without a known width, the whole line has to fit. See below.
      if (mode == DiffOutMode::kStat && !columns && shown.size() + 7 + ins + del > width) return false;
      rows.push_back({std::move(shown), ins, del, false});
      total_ins += ins;
      total_del += del;
    }

    if (rows.empty()) {
      payload_out.clear();
      return true;
    }
    if (mode == DiffOutMode::kNumstat) {
      std::string out;
      for (const StatRow& r : rows) {
        if (r.is_binary) {
          out.append("-\t-\t");
        } else {
          out.append(std::to_string(r.ins));
          out.push_back('\t');
          out.append(std::to_string(r.del));
          out.push_back('\t');
        }
        out.append(r.shown);
        out.push_back('\n');
      }
      payload_out = std::move(out);
      return true;
    }
    if (mode == DiffOutMode::kShortstat) {
      payload_out = FormatStatSummary(rows.size(), total_ins, total_del);
      return true;
    }
    // DiffOutMode::kStat
    size_t max_name = 0;
    size_t max_change = 0;
    size_t bin_width = 0;
    size_t num_width = 0;
    for (const StatRow& r : rows) {
      max_name = std::max(max_name, r.shown.size());
      if (r.is_binary) {
        bin_width = std::max(bin_width, 14 + DecimalDigits(r.ins) + DecimalDigits(r.del));
        num_width = 3;
      } else {
        max_change = std::max(max_change, r.ins + r.del);
      }
    }
    num_width = std::max(num_width, DecimalDigits(max_change));
    StatLayout layout = LayOutStat(width, max_name, max_change, num_width, bin_width);
    if (!columns && (max_name > kMaxStatName || layout.graph_width < max_change ||
                     max_name + num_width + 6 + max_change > width)) {
      return false;
    }
    auto scale = [&](size_t n) {
      return n ? 1 + n * (layout.graph_width - 1) / max_change : 0;
    };

    std::string out;
    for (const StatRow& r : rows) {
      std::string name = r.shown;
      size_t name_width = layout.name_width;
      out.push_back(' ');
      if (name.size() > name_width) {
        out.append("...");
        name_width = name_width > 3 ? name_width - 3 : 0;
        name.erase(0, name.size() - name_width);
        size_t slash = name.find('/');
        if (slash != std::string::npos) name.erase(0, slash);
      }
      out.append(name);
      out.append(name_width - name.size(), ' ');
      out.append(" | ");
      std::string num = r.is_binary ? "Bin" : std::to_string(r.ins + r.del);
      out.append(num_width - num.size(), ' ');
      out.append(num);
      size_t ins = r.ins, del = r.del;
      if (r.is_binary) {
        if (ins || del) {
          out.push_back(' ');
          if (color) out.append(kRed);
          out.append(std::to_string(del));
          if (color) out.append(kReset);
          out.append(" -> ");
          if (color) out.append(kGreen);
          out.append(std::to_string(ins));
          if (color) out.append(kReset);
          out.append(" bytes");
        }
        out.push_back('\n');
        continue;
      }
      if (layout.graph_width <= max_change) {
        size_t total = scale(ins + del);
        if (total < 2 && ins && del) total = 2;
        if (ins < del) {
          ins = scale(ins);
          del = total - ins;
        } else {
          del = scale(del);
          ins = total - del;
        }
      }
      if (r.ins + r.del > 0) {
        out.push_back(' ');
        if (ins > 0) {
          if (color) out.append(kGreen);
          out.append(ins, '+');
          if (color) out.append(kReset);
        }
        if (del > 0) {
          if (color) out.append(kRed);
          out.append(del, '-');
          if (color) out.append(kReset);
        }
      }
      out.push_back('\n');
    }
    out.append(FormatStatSummary(rows.size(), total_ins, total_del));
    payload_out = std::move(out);
    return true;
  }

  // DiffOutMode::kPatch
  git_odb* odb = nullptr;
  if (git_repository_odb(&odb, repo->repo()) != 0) odb = nullptr;
  ON_SCOPE_EXIT(&) {
    if (odb) git_odb_free(odb);
  };
  unsigned abbrev_width = AbbrevWidth(repo->repo(), cfg);

  std::string out;
  auto EmitHeader = [&](const std::string& line) {
    if (color) out.append("\x1b[1m");
    out.append(line);
    if (color) out.append(kReset);
    out.push_back('\n');
  };

  for (const Item& item : items) {
    std::string shown = QuoteIfNeeded(item.path, false);
    // Git ends names that contain a space with a tab in these lines.
    std::string label = shown.find(' ') == std::string::npos ? shown : shown + "\t";
    if (item.is_sub) {
      std::string old_hex, new_hex;
      if (const TreeChange* c = item.sub.change) {
        old_hex = git_oid_tostr_s(&c->old_id);
        new_hex = git_oid_tostr_s(&c->new_id);
      } else if (!item.sub.sub || item.sub.sub->expected_oid.empty() || item.sub.sub->head_oid.empty()) {
        return false;
      } else {
        // Dirty same-commit submodule (new_commits was already rejected for kPatch above).
        old_hex = item.sub.sub->expected_oid;
        new_hex = item.sub.sub->head_oid + "-dirty";
      }
      EmitHeader("diff --git a/" + shown + " b/" + shown);
      if (const TreeChange* c = item.sub.change) {
        EmitHeader("index " + ShortOid(odb, c->old_id, abbrev_width) + ".." +
                   ShortOid(odb, c->new_id, abbrev_width) + " 160000");
      }
      EmitHeader("--- a/" + label);
      EmitHeader("+++ b/" + label);
      if (color) out.append("\x1b[36m");
      out.append("@@ -1 +1 @@");
      if (color) out.append(kReset);
      out.push_back('\n');
      if (color) out.append(kRed);
      out.append("-Subproject commit ");
      out.append(old_hex);
      if (color) out.append(kReset);
      out.push_back('\n');
      if (color) out.append("\x1b[32m+\x1b[m\x1b[32m");
      else out.push_back('+');
      out.append("Subproject commit ");
      out.append(new_hex);
      if (color) out.append(kReset);
      out.push_back('\n');
      if (out.size() > kMaxDirectDiffBytes) return false;
      continue;
    }

    const git_diff_delta* d = git_diff_get_delta(diff, item.delta_idx);
    if (d->status != GIT_DELTA_MODIFIED && d->status != GIT_DELTA_ADDED &&
        d->status != GIT_DELTA_DELETED) {
      return false;
    }
    if (d->old_file.mode == GIT_FILEMODE_LINK || d->new_file.mode == GIT_FILEMODE_LINK ||
        d->old_file.mode == GIT_FILEMODE_COMMIT || d->new_file.mode == GIT_FILEMODE_COMMIT) {
      return false;
    }
    if (d->status == GIT_DELTA_MODIFIED && d->old_file.mode != d->new_file.mode) return false;

    git_patch* patch = nullptr;
    if (git_patch_from_diff(&patch, diff, item.delta_idx) != 0 || !patch) return false;
    ON_SCOPE_EXIT(=) { git_patch_free(patch); };
    const git_diff_delta* pd = git_patch_get_delta(patch);
    if (pd->flags & GIT_DIFF_FLAG_BINARY) return false;

    size_t nhunks = git_patch_num_hunks(patch);
    if (pd->status == GIT_DELTA_MODIFIED && nhunks == 0) continue;

    if (pd->status != GIT_DELTA_DELETED && git_oid_is_zero(&pd->new_file.id)) return false;
    if (pd->status != GIT_DELTA_ADDED && git_oid_is_zero(&pd->old_file.id)) return false;
    // The index has the ID of an empty file for `git add -N`.
    std::string old_hex = pd->status == GIT_DELTA_ADDED
                              ? std::string(abbrev_width, '0')
                              : ShortOid(odb, pd->old_file.id, abbrev_width);
    std::string new_hex = git_oid_is_zero(&pd->new_file.id)
                              ? std::string(abbrev_width, '0')
                              : ShortOid(odb, pd->new_file.id, abbrev_width);

    EmitHeader("diff --git a/" + shown + " b/" + shown);
    if (pd->status == GIT_DELTA_ADDED) {
      EmitHeader("new file mode " + FormatOctalMode(pd->new_file.mode));
      EmitHeader("index " + old_hex + ".." + new_hex);
    } else if (pd->status == GIT_DELTA_DELETED) {
      EmitHeader("deleted file mode " + FormatOctalMode(pd->old_file.mode));
      EmitHeader("index " + old_hex + ".." + new_hex);
    } else {
      EmitHeader("index " + old_hex + ".." + new_hex + " " + FormatOctalMode(pd->old_file.mode));
    }

    if (nhunks > 0) {
      EmitHeader(pd->status == GIT_DELTA_ADDED ? "--- /dev/null" : ("--- a/" + label));
      EmitHeader(pd->status == GIT_DELTA_DELETED ? "+++ /dev/null" : ("+++ b/" + label));
      for (size_t h = 0; h != nhunks; ++h) {
        const git_diff_hunk* hunk = nullptr;
        size_t nlines = 0;
        if (git_patch_get_hunk(&hunk, &nlines, patch, h) != 0 || !hunk) return false;
        std::string hdr(hunk->header, hunk->header_len);
        // Git also trims the function name after shortening it.
        while (!hdr.empty() && std::isspace(static_cast<unsigned char>(hdr.back()))) hdr.pop_back();
        if (!color) {
          out.append(hdr);
          out.push_back('\n');
        } else {
          size_t end_at = hdr.find(" @@", 2);
          if (end_at == std::string::npos) return false;
          end_at += 3;
          out.append("\x1b[36m");
          out.append(hdr, 0, end_at);
          out.append(kReset);
          if (end_at < hdr.size() && hdr[end_at] == ' ') {
            out.append(" \x1b[m");
            out.append(hdr, end_at + 1, std::string::npos);
            out.append(kReset);
          }
          out.push_back('\n');
        }
        for (size_t l = 0; l != nlines; ++l) {
          const git_diff_line* line = nullptr;
          if (git_patch_get_line_in_hunk(&line, patch, h, l) != 0 || !line) return false;
          if (line->origin == GIT_DIFF_LINE_CONTEXT_EOFNL ||
              line->origin == GIT_DIFF_LINE_ADD_EOFNL ||
              line->origin == GIT_DIFF_LINE_DEL_EOFNL) {
            out.append("\n\\ No newline at end of file");
            if (color) out.append(kReset);
            out.push_back('\n');
          } else {
            const char* p = line->content;
            size_t len = line->content_len;
            bool has_nl = (len > 0 && p[len - 1] == '\n');
            size_t body_len = has_nl ? len - 1 : len;
            if (line->origin == GIT_DIFF_LINE_ADDITION) {
              if (color && body_len > 0 &&
                  (p[body_len - 1] == ' ' || p[body_len - 1] == '\t' || p[body_len - 1] == '\r')) {
                return false;  // Let Git apply whitespace-error highlighting.
              }
              if (!color) {
                out.push_back('+');
              } else if (!body_len) {
                if (h + 1 == nhunks) return false;  // Git highlights blank lines at the end.
                out.append("\x1b[32m+");
              } else {
                // Git leaves the indentation up to the last tab uncolored.
                size_t indent = 0;
                while (indent != body_len && p[indent] == '\t') ++indent;
                size_t text = indent;
                while (text != body_len && p[text] == ' ') ++text;
                if (text != indent && text != body_len && p[text] == '\t') return false;
                out.append("\x1b[32m+\x1b[m");
                out.append(p, indent);
                out.append("\x1b[32m");
                p += indent;
                body_len -= indent;
              }
              out.append(p, body_len);
              if (color) out.append(kReset);
              if (has_nl) out.push_back('\n');
            } else if (line->origin == GIT_DIFF_LINE_DELETION) {
              if (color) out.append(kRed);
              out.push_back('-');
              out.append(p, body_len);
              if (color) out.append(kReset);
              if (has_nl) out.push_back('\n');
            } else if (line->origin == GIT_DIFF_LINE_CONTEXT) {
              out.push_back(' ');
              out.append(p, body_len);
              if (color) out.append(kReset);
              if (has_nl) out.push_back('\n');
            } else {
              return false;
            }
          }
          if (out.size() > kMaxDirectDiffBytes) return false;
        }
      }
    }
    if (out.size() > kMaxDirectDiffBytes) return false;
  }

  payload_out = std::move(out);
  return true;
}

struct TreeDiffFormat {
  DiffOutMode mode = DiffOutMode::kPatch;
  bool name_only = false;
  bool name_status = false;
  bool color = false;
  bool no_renames = false;
  size_t columns = 0;
  uint32_t context_lines = 3;
  uint32_t xdiff_flags = 0;
};

// Renders the differences between two trees, or returns false if Git has to.
bool RenderTreeDiff(Repo* repo, git_config* cfg, const std::string& workdir, const TreePair& trees,
                    const std::vector<std::string>& pathspecs, const TreeDiffFormat& format,
                    std::string& payload) {
  payload.clear();
  if (!HasPlainDiffRenderConfig(cfg)) return false;
  git_odb* odb = nullptr;
  if (git_repository_odb(&odb, repo->repo()) != 0) return false;
  ON_SCOPE_EXIT(=) { git_odb_free(odb); };

  // Git repeats all the work after a fallback, so stop at the first change that needs one.
  bool list = format.name_only || format.name_status;
  size_t max_changes = list ? kMaxTreeDiffNames : kMaxTreeDiffFiles;
  // With whitespace options, files can be missing from the output.
  bool short_names = !list && format.mode == DiffOutMode::kStat && !format.columns &&
                     !format.xdiff_flags;
  RenameCheck renames(odb);
  TreeChanges changes;
  auto accept = [&](const std::string& path, const TreeChange& c) {
    if (changes.size() >= max_changes || !IsPlainAsciiPath(path)) return false;
    if (short_names && path.size() > kMaxStatName) return false;
    bool was_sub = c.old_mode == GIT_FILEMODE_COMMIT, is_sub = c.new_mode == GIT_FILEMODE_COMMIT;
    if (!list && (c.status == 'T' || was_sub != is_sub)) return false;
    return format.no_renames || !renames.Add(c);
  };
  if (!CompareTrees(repo->repo(), trees.old_tree.get(), trees.new_tree.get(), "", pathspecs, accept,
                    changes)) {
    return false;
  }

  std::map<std::string, char> dirty;
  std::unordered_map<std::string, DiffSubEntry> subs;
  for (const auto& kv : changes) {
    const TreeChange& c = kv.second;
    if (c.old_mode == GIT_FILEMODE_COMMIT && c.new_mode == GIT_FILEMODE_COMMIT) {
      DiffSubEntry entry;
      entry.new_commits = true;
      entry.change = &c;
      subs[kv.first] = entry;
    }
    dirty[kv.first] = c.status;
  }

  // Only ignore=all hides submodules with other commits.
  ConfigMap settings = subs.empty() ? ReadOutputSettings(cfg) : ComputeHints(cfg, workdir, {}).settings;
  std::string name;
  for (auto it = settings.begin(); it != settings.end();) {
    bool harmless = SubmoduleName(it->first, ".ignore", name) &&
                    (it->second == "dirty" || it->second == "untracked" || it->second == "none" ||
                     changes.empty());
    it = harmless ? settings.erase(it) : std::next(it);
  }
  if (!HasPlainConfig(settings, PlainDomain::kDiff, format.color)) return false;
  if (changes.empty()) return true;

  if (list) {
    for (const auto& kv : dirty) {
      if (format.name_status) {
        payload.push_back(kv.second);
        payload.push_back('\t');
      }
      payload.append(QuoteIfNeeded(kv.first, false));
      payload.push_back('\n');
    }
    return true;
  }
  return TryRenderDirectDiff(repo, cfg, nullptr, false, &trees, format.columns, format.mode,
                             format.color, false, format.context_lines, format.xdiff_flags, dirty,
                             subs, payload);
}

bool HandleDiff(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
                const git_oid* head_target, const std::string& workdir,
                const std::string& target_dir, const std::string& cwd_rel,
                const std::vector<std::string>& prefix_args, const std::vector<std::string>& args,
                size_t start, bool tty, size_t columns, const std::string& req_id, std::string& out,
                RepoHints& hints_out, bool& hints_ready) {
  enum class IgnoreSub { kNone, kDirty, kAll };
  bool cached = false;
  bool is_head = false;
  IgnoreSub ignore_sub = IgnoreSub::kNone;
  bool explicit_ignore_sub = false;
  bool name_only = false;
  bool name_status = false;
  bool stat_flag = false;
  bool numstat_flag = false;
  bool shortstat_flag = false;
  bool patch_flag = false;
  int color_opt = -1;  // -1=auto, 0=never, 1=always
  uint32_t context_lines = 3;
  uint32_t xdiff_flags = 0;
  bool other_flags = false;
  bool other_direct_flags = false;
  bool no_renames = false;
  bool after_dashdash = false;
  std::vector<std::string> raw_pathspecs;
  std::vector<bool> pathspec_after_dd;

  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (after_dashdash) {
      raw_pathspecs.push_back(a);
      pathspec_after_dd.push_back(true);
      continue;
    }
    if (a == "--") {
      after_dashdash = true;
      continue;
    }
    if (a == "--cached" || a == "--staged") {
      cached = true;
    } else if (a == "HEAD" && !is_head && raw_pathspecs.empty()) {
      is_head = true;
    } else if (a == "--ignore-submodules=dirty") {
      ignore_sub = IgnoreSub::kDirty;
      explicit_ignore_sub = true;
    } else if (a == "--ignore-submodules=all" || a == "--ignore-submodules") {
      ignore_sub = IgnoreSub::kAll;
      explicit_ignore_sub = true;
    } else if (a == "--ignore-submodules=none") {
      ignore_sub = IgnoreSub::kNone;
      explicit_ignore_sub = true;
    } else if (a == "--name-only") {
      name_only = true;
    } else if (a == "--name-status") {
      name_status = true;
    } else if (a == "--stat") {
      stat_flag = true;
      other_flags = true;
    } else if (a == "--numstat") {
      numstat_flag = true;
      other_flags = true;
    } else if (a == "--shortstat") {
      shortstat_flag = true;
      other_flags = true;
    } else if (a == "-p" || a == "--patch") {
      patch_flag = true;
      other_flags = true;
    } else if (a == "--no-color" || a == "--color=never") {
      color_opt = 0;
    } else if (a == "--color=auto") {
      color_opt = -1;
    } else if (a == "--color" || a == "--color=always") {
      color_opt = 1;
      other_flags = true;
    } else if (a == "--no-ext-diff") {
      other_flags = true;
    } else if (a == "-w" || a == "--ignore-all-space") {
      xdiff_flags |= GIT_DIFF_IGNORE_WHITESPACE;
      other_flags = true;
    } else if (a == "-b" || a == "--ignore-space-change") {
      xdiff_flags |= GIT_DIFF_IGNORE_WHITESPACE_CHANGE;
      other_flags = true;
    } else if (a == "--ignore-space-at-eol") {
      xdiff_flags |= GIT_DIFF_IGNORE_WHITESPACE_EOL;
      other_flags = true;
    } else if (a == "--ignore-blank-lines") {
      xdiff_flags |= GIT_DIFF_IGNORE_BLANK_LINES;
      other_flags = true;
    } else if (a == "--minimal") {
      xdiff_flags |= GIT_DIFF_MINIMAL;
      other_flags = true;
    } else if (a == "--patience") {
      xdiff_flags |= GIT_DIFF_PATIENCE;
      other_flags = true;
    } else if (StartsWith(a, "-U") && a.size() > 2) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(2), n)) return false;
      context_lines = static_cast<uint32_t>(n);
      other_flags = true;
    } else if (StartsWith(a, "--unified=") && a.size() > 10) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(10), n)) return false;
      context_lines = static_cast<uint32_t>(n);
      other_flags = true;
    } else if (a == "--no-renames") {
      no_renames = true;
    } else if (IsSafeDiffFlag(a)) {
      other_flags = true;
      other_direct_flags = true;
    } else if (!a.empty() && a[0] != '-') {
      raw_pathspecs.push_back(a);
      pathspec_after_dd.push_back(false);
    } else {
      return false;
    }
  }

  int out_modes = (name_only ? 1 : 0) + (name_status ? 1 : 0) + (stat_flag ? 1 : 0) +
                  (numstat_flag ? 1 : 0) + (shortstat_flag ? 1 : 0) + (patch_flag ? 1 : 0);
  DiffOutMode mode = stat_flag ? DiffOutMode::kStat
                     : numstat_flag ? DiffOutMode::kNumstat
                     : shortstat_flag ? DiffOutMode::kShortstat
                                      : DiffOutMode::kPatch;

  // Differences between commits don't depend on the working tree or the index.
  std::vector<std::string> positionals;
  if (is_head) positionals.push_back("HEAD");
  for (size_t i = 0; i != raw_pathspecs.size() && !pathspec_after_dd[i]; ++i) {
    positionals.push_back(raw_pathspecs[i]);
  }
  TreePair trees;
  size_t num_revs = 0;
  if (!positionals.empty() && !cached) {
    ParseDiffRange(repo->repo(), target_dir, positionals, after_dashdash, trees, num_revs);
  }
  if (trees.new_tree) {
    std::vector<std::string> raw(raw_pathspecs.begin() + (num_revs - is_head), raw_pathspecs.end());
    std::vector<std::string> specs;
    TreeDiffFormat format;
    format.mode = mode;
    format.name_only = name_only;
    format.name_status = name_status;
    format.color = color_opt == 1;
    format.no_renames = no_renames;
    format.columns = columns;
    format.context_lines = context_lines;
    format.xdiff_flags = xdiff_flags;
    std::string payload;
    if (!tty && !other_direct_flags && !explicit_ignore_sub && out_modes <= 1 &&
        ResolveStatusPathspecs(raw, target_dir, workdir, specs) &&
        !ReplacesObjects(repo->repo()) &&
        RenderTreeDiff(repo, cfg, workdir, trees, specs, format, payload)) {
      ReplyDone(req_id, 0, payload, out);
    } else {
      ReplyFallback(req_id, out);  // Skipping clean submodules wouldn't help.
    }
    return true;
  }
  if (no_renames) {
    other_flags = true;
    other_direct_flags = true;
  }

  if (cached && is_head) return false;
  if ((cached || is_head) && !head_target) return false;

  bool has_pathspecs = !raw_pathspecs.empty();
  std::vector<std::string> pathspecs;
  if (has_pathspecs) {
    if (!ResolveStatusPathspecs(raw_pathspecs, target_dir, workdir, pathspecs)) return false;
    for (size_t i = 0; i != raw_pathspecs.size(); ++i) {
      if (pathspec_after_dd[i]) continue;
      git_object* rev_obj = nullptr;
      if (git_revparse_single(&rev_obj, repo->repo(), raw_pathspecs[i].c_str()) == 0) {
        git_object_free(rev_obj);
        return false;  // Revision or ref, not a pathspec.
      }
      Stat st;
      std::string full = pathspecs[i].empty() ? workdir : (workdir + "/" + pathspecs[i]);
      if (!PathStat(full, st)) return false;  // Let Git handle missing/ambiguous args.
    }
  }

  bool scan_subs = !cached && FileExists(workdir + "/.gitmodules");
  bool sub_untracked = explicit_ignore_sub && ignore_sub == IgnoreSub::kNone;
  bool skip_gitlinks = scan_subs && ignore_sub != IgnoreSub::kAll;
  IndexStats stats =
      repo->GetIndexStats(head_target, cfg, true, !cached, false, skip_gitlinks);
  std::vector<SubmoduleResult> subs;
  if (scan_subs) {
    subs = ScanSubmodules(opts, cache, repo, workdir, true, true, false, false, false,
                          sub_untracked);
  }
  hints_out = ComputeHints(cfg, workdir, subs);
  hints_ready = true;

  bool direct_list = !is_head && !other_flags && (name_only != name_status);
  bool want_color =
      (color_opt == 1) || (color_opt == -1 && tty && !direct_list && !numstat_flag && !shortstat_flag);
  if (!HasPlainConfig(hints_out.settings, PlainDomain::kDiff, direct_list ? false : want_color)) {
    return false;
  }
  if (stats.num_conflicted > 0) return false;

  std::map<std::string, PathStatus> tracked;
  for (const FileChange& c : stats.changes) {
    if (c.code[0] == 'S') {
      tracked[c.path].x = c.code[1];
    } else if (c.code[0] == 'U') {
      tracked[c.path].y = c.code[1];
    }
  }

  std::map<std::string, char> dirty;
  std::unordered_map<std::string, DiffSubEntry> sub_dirty;
  bool any_dirty_sub = false;
  if (cached) {
    for (const auto& kv : tracked) {
      if (kv.second.x != ' ') dirty[kv.first] = kv.second.x;
    }
  } else {
    for (const auto& kv : tracked) {
      if (kv.second.y != ' ') {
        dirty[kv.first] = kv.second.y;
      } else if (is_head && kv.second.x != ' ') {
        dirty[kv.first] = kv.second.x;
      }
    }
    if (ignore_sub != IgnoreSub::kAll) {
      for (const SubmoduleResult& s : subs) {
        if (s.nested || s.state == '-') continue;
        bool new_commits = (s.state == '+');
        bool dirty_content = (ignore_sub == IgnoreSub::kNone) &&
                             (s.staged || s.unstaged || s.conflicted ||
                              (explicit_ignore_sub && s.untracked > 0));
        if (new_commits || dirty_content) {
          any_dirty_sub = true;
          if (!dirty.count(s.path)) dirty[s.path] = 'M';
          sub_dirty[s.path] = {&s, new_commits, dirty_content};
        }
      }
    }
  }

  if (has_pathspecs) {
    for (auto it = dirty.begin(); it != dirty.end();) {
      it = MatchesPathspecs(it->first, pathspecs) ? std::next(it) : dirty.erase(it);
    }
  }

  if (dirty.empty()) {
    ReplyDone(req_id, 0, "", out);
    return true;
  }

  bool maybe_rename = cached && stats.num_staged_new > 0 && stats.num_staged_deleted > 0;
  if (direct_list && !maybe_rename) {
    bool all_ascii = true;
    for (const auto& kv : dirty) {
      if (!IsPlainAsciiPath(kv.first)) {
        all_ascii = false;
        break;
      }
    }
    if (all_ascii) {
      std::string payload;
      for (const auto& kv : dirty) {
        std::string shown = QuoteIfNeeded(kv.first, false);
        if (name_only) {
          payload.append(shown);
        } else {
          payload.push_back(kv.second);
          payload.push_back('\t');
          payload.append(shown);
        }
        payload.push_back('\n');
      }
      ReplyDone(req_id, 0, payload, out);
      return true;
    }
  }

  if (!is_head && !maybe_rename && !other_direct_flags && !name_only && !name_status &&
      out_modes <= 1) {
    bool render_color =
        (mode == DiffOutMode::kPatch || mode == DiffOutMode::kStat) &&
        (color_opt == 1 || (color_opt == -1 && tty));
    std::string payload;
    if (TryRenderDirectDiff(repo, cfg, head_target, cached, nullptr, columns, mode, render_color, tty,
                            context_lines, xdiff_flags, dirty, sub_dirty, payload)) {
      ReplyDone(req_id, 0, payload, out);
      return true;
    }
  }

  if (has_pathspecs) return false;

  size_t max_paths = is_head ? kMaxDiffHeadPaths : kMaxDiffPaths;
  if (dirty.size() <= max_paths) {
    std::vector<std::string> rw = prefix_args;
    rw.push_back("--literal-pathspecs");
    rw.push_back("diff");
    for (size_t i = start; i < args.size(); ++i) rw.push_back(args[i]);
    if (!cached && !explicit_ignore_sub && !any_dirty_sub) {
      rw.push_back("--ignore-submodules=dirty");
    }
    rw.push_back("--");
    for (const auto& kv : dirty) rw.push_back(ToDisplayPath(cwd_rel, kv.first));
    ReplyRewriteKind(req_id, 'R', rw, out);
    return true;
  }
  return false;
}

bool IsValidUtf8(const char* p, size_t len) {
  for (size_t i = 0; i < len;) {
    unsigned char c = p[i];
    size_t n = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : (c & 0xf0) == 0xe0 ? 3
               : c >= 0xf0 && c < 0xf5 ? 4 : 0;
    if (!n || len - i < n) return false;
    for (size_t k = 1; k != n; ++k) {
      if ((p[i + k] & 0xc0) != 0x80) return false;
    }
    unsigned char next = n > 2 ? p[i + 1] : 0;
    if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) || (c == 0xf0 && next < 0x90) ||
        (c == 0xf4 && next >= 0x90)) {
      return false;
    }
    i += n;
  }
  return true;
}

// Prints the files in `git show REV:PATH...`.
bool ShowBlobs(git_repository* r, git_config* cfg, const std::vector<std::string>& names,
               std::string& payload) {
  constexpr size_t kMaxShowBytes = 8 * 1024 * 1024;
  for (const std::string& name : names) {
    size_t colon = name.find(':');
    std::string path = name.substr(colon + 1);
    if (path.find('\\') != std::string::npos) return false;
    for (const std::string& part : Split(path, '/')) {
      if (part.empty() || part == "." || part == "..") return false;
    }
    ObjectPtr rev(nullptr, git_object_free);
    TreePtr tree(nullptr, git_tree_free);
    if (ResolveRev(r, name.substr(0, colon), rev) != RevKind::kObject ||
        !PeelToTree(rev.get(), tree)) {
      return false;
    }
    git_tree_entry* entry = nullptr;
    if (git_tree_entry_bypath(&entry, tree.get(), path.c_str()) != 0) return false;
    ON_SCOPE_EXIT(=) { git_tree_entry_free(entry); };
    if (git_tree_entry_type(entry) != GIT_OBJECT_BLOB) return false;
    const char* driver = nullptr;
    if (git_attr_get(&driver, r, 0, path.c_str(), "diff") != 0) return false;
    if (git_attr_value(driver) == GIT_ATTR_VALUE_STRING) {
      git_config_entry* textconv = nullptr;
      std::string key = "diff." + std::string(driver) + ".textconv";
      int error = git_config_get_entry(&textconv, cfg, key.c_str());
      git_config_entry_free(textconv);
      if (error != GIT_ENOTFOUND) return false;
    }
    git_blob* blob = nullptr;
    if (git_blob_lookup(&blob, r, git_tree_entry_id(entry)) != 0) return false;
    ON_SCOPE_EXIT(=) { git_blob_free(blob); };
    const char* data = static_cast<const char*>(git_blob_rawcontent(blob));
    size_t size = git_blob_rawsize(blob);
    // Some clients decode replies as text.
    if (payload.size() + size > kMaxShowBytes || (size && std::memchr(data, 0, size)) ||
        !IsValidUtf8(data, size)) {
      return false;
    }
    payload.append(data, size);
  }
  return true;
}

enum class DateStyle { kDefault, kShort, kIso };

// Formats like `git log --date=...`, in the time zone of the commit.
bool FormatDate(const git_time& when, DateStyle style, std::string& out) {
  std::time_t local = static_cast<std::time_t>(when.time + when.offset * 60);
  if (when.time < 0 || local < 0) return false;
  std::tm tm = {};
#ifdef _WIN32
  if (gmtime_s(&tm, &local) != 0) return false;
#else
  if (!gmtime_r(&local, &tm)) return false;
#endif
  static const char kDays[] = "SunMonTueWedThuFriSat";
  static const char kMonths[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  int offset = std::abs(when.offset);
  char zone[16], buf[96];
  std::snprintf(zone, sizeof(zone), "%c%02d%02d", when.sign == '-' ? '-' : '+', offset / 60,
                offset % 60);
  if (style == DateStyle::kDefault) {
    std::snprintf(buf, sizeof(buf), "%.3s %.3s %d %02d:%02d:%02d %d %s", kDays + 3 * tm.tm_wday,
                  kMonths + 3 * tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  tm.tm_year + 1900, zone);
  } else {
    int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                          tm.tm_mday);
    if (style == DateStyle::kIso) {
      std::snprintf(buf + n, sizeof(buf) - n, " %02d:%02d:%02d %s", tm.tm_hour, tm.tm_min,
                    tm.tm_sec, zone);
    }
  }
  out = buf;
  return true;
}

// Expands the common placeholders of --format. Returns false for the others.
bool ExpandCommitFormat(const std::string& format, git_commit* commit, const std::string& abbrev,
                        DateStyle date_style, std::string& out) {
  const git_signature* author = git_commit_author(commit);
  const git_signature* committer = git_commit_committer(commit);
  for (size_t i = 0; i != format.size(); ++i) {
    if (format[i] != '%') {
      out.push_back(format[i]);
      continue;
    }
    if (++i == format.size()) return false;
    char c = format[i];
    if (c == 'H') {
      out.append(git_oid_tostr_s(git_commit_id(commit)));
    } else if (c == 'h') {
      out.append(abbrev);
    } else if (c == 'T') {
      out.append(git_oid_tostr_s(git_commit_tree_id(commit)));
    } else if (c == 's') {
      out.append(CommitSubject(git_commit_message_raw(commit)));
    } else if (c == 'B') {
      out.append(git_commit_message_raw(commit));
    } else if (c == 'n') {
      out.push_back('\n');
    } else if (c == '%') {
      out.push_back('%');
    } else if (c == 'a' || c == 'c') {
      if (++i == format.size()) return false;
      const git_signature* who = c == 'a' ? author : committer;
      std::string date;
      switch (format[i]) {
        case 'n': out.append(who->name); break;
        case 'e': out.append(who->email); break;
        case 't': out.append(std::to_string(who->when.time)); break;
        case 'd':
        case 's':
        case 'i': {
          DateStyle style = format[i] == 'd' ? date_style
                            : format[i] == 's' ? DateStyle::kShort
                                               : DateStyle::kIso;
          if (!FormatDate(who->when, style, date)) return false;
          out.append(date);
          break;
        }
        default: return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

// `git show REV:PATH...` and `git show [COMMIT]` with the common formats. Git uses a pager in
// terminals, so this only replaces output that goes elsewhere.
bool HandleShow(Repo* repo, git_config* cfg, const std::string& workdir,
                const std::string& target_dir, const std::vector<std::string>& args, size_t start,
                bool tty, size_t columns, const std::string& req_id, std::string& out) {
  if (tty) return false;
  git_repository* r = repo->repo();
  enum class Header { kMedium, kOneline, kFormat };
  Header header = Header::kMedium;
  std::string user_format;
  DateStyle date_style = DateStyle::kDefault;
  TreeDiffFormat format;
  bool no_patch = false, has_dashdash = false;
  int modes = 0, headers = 0;
  size_t num_options = 0;
  std::vector<std::string> positionals, raw_paths;
  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (has_dashdash) {
      raw_paths.push_back(a);
      continue;
    }
    if (a == "--") {
      has_dashdash = true;
      continue;
    }
    if (a.empty()) return false;
    if (a[0] != '-') {
      positionals.push_back(a);
      continue;
    }
    ++num_options;
    if (a == "-s" || a == "--no-patch") {
      no_patch = true;
      ++modes;
    } else if (a == "--stat") {
      format.mode = DiffOutMode::kStat;
      ++modes;
    } else if (a == "--numstat") {
      format.mode = DiffOutMode::kNumstat;
      ++modes;
    } else if (a == "--shortstat") {
      format.mode = DiffOutMode::kShortstat;
      ++modes;
    } else if (a == "-p" || a == "--patch") {
      ++modes;
    } else if (a == "--name-only") {
      format.name_only = true;
      ++modes;
    } else if (a == "--name-status") {
      format.name_status = true;
      ++modes;
    } else if (a == "--oneline") {
      header = Header::kOneline;
      ++headers;
    } else if (StartsWith(a, "--format=") || StartsWith(a, "--pretty=")) {
      user_format = a.substr(9);
      ++headers;
      if (user_format == "oneline" || user_format == "short" || user_format == "full") return false;
      if (user_format == "medium") continue;
      if (StartsWith(user_format, "tformat:")) {
        user_format.erase(0, 8);
      } else if (!user_format.empty() && user_format.find('%') == std::string::npos) {
        return false;  // Another built-in or configured format.
      } else if (StartsWith(user_format, "format:")) {
        return false;  // Ends without a newline.
      }
      header = Header::kFormat;
    } else if (a == "--date=short") {
      date_style = DateStyle::kShort;
    } else if (a == "--date=iso") {
      date_style = DateStyle::kIso;
    } else if (a == "--no-renames") {
      format.no_renames = true;
    } else if (a == "-w" || a == "--ignore-all-space") {
      format.xdiff_flags |= GIT_DIFF_IGNORE_WHITESPACE;
    } else if (a == "-b" || a == "--ignore-space-change") {
      format.xdiff_flags |= GIT_DIFF_IGNORE_WHITESPACE_CHANGE;
    } else if (StartsWith(a, "-U")) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(2), n)) return false;
      format.context_lines = static_cast<uint32_t>(n);
    } else if (a != "--no-color" && a != "--color=never" && a != "--no-ext-diff" &&
               a != "--no-decorate") {
      return false;
    }
  }
  if (modes > 1 || headers > 1 || ReplacesObjects(r)) return false;

  std::string payload;
  size_t num_blobs = std::count_if(positionals.begin(), positionals.end(), [](const auto& a) {
    return a.find(':') != std::string::npos;
  });
  if (num_blobs) {
    if (num_blobs != positionals.size() || num_options || !raw_paths.empty()) return false;
    for (const std::string& a : positionals) {
      if (!has_dashdash && NamesFile(target_dir, a)) return false;
    }
    if (!ShowBlobs(r, cfg, positionals, payload)) return false;
    ReplyDone(req_id, 0, payload, out);
    return true;
  }

  if (positionals.size() > 1) return false;
  ObjectPtr object(nullptr, git_object_free);
  std::string rev = positionals.empty() ? "HEAD" : positionals[0];
  if (ResolveRev(r, rev, object) != RevKind::kObject ||
      git_object_type(object.get()) != GIT_OBJECT_COMMIT ||
      (!has_dashdash && NamesFile(target_dir, rev))) {
    return false;
  }
  git_commit* commit = reinterpret_cast<git_commit*>(object.get());
  if (git_commit_parentcount(commit) > 1 && (!no_patch || header == Header::kMedium)) return false;

  // Settings that change the header or add to it.
  ConfigMap settings = ReadConfig(cfg, "^(log|notes|mailmap|format|i18n|color)\\.|^core\\.notesref$");
  for (const auto& kv : settings) {
    if (!StartsWith(kv.first, "color.") && kv.first != "i18n.commitencoding") return false;
    if (ToLowerAscii(kv.second).find("always") != std::string::npos) return false;
  }
  git_reference* notes = nullptr;
  if (git_reference_lookup(&notes, r, "refs/notes/commits") != GIT_ENOTFOUND) {
    git_reference_free(notes);
    return false;
  }
  const char* encoding = git_commit_message_encoding(commit);
  if (encoding && ToLowerAscii(encoding) != "utf-8") return false;
  const char* message = git_commit_message_raw(commit);
  const git_signature* author = git_commit_author(commit);
  const git_signature* committer = git_commit_committer(commit);
  if (!message || !author || !committer) return false;
  for (const char* text : {message, static_cast<const char*>(author->name),
                           static_cast<const char*>(committer->name)}) {
    if (!IsValidUtf8(text, std::strlen(text))) return false;
  }

  auto get_abbrev = [&] {
    git_odb* odb = nullptr;
    if (git_repository_odb(&odb, r) != 0) odb = nullptr;
    std::string res = ShortOid(odb, *git_commit_id(commit), AbbrevWidth(r, cfg));
    git_odb_free(odb);
    return res;
  };
  bool separate = true;
  if (header == Header::kOneline) {
    payload = get_abbrev() + " " + CommitSubject(message) + "\n";
    separate = false;
  } else if (header == Header::kFormat) {
    if (user_format.empty()) {
      separate = false;
    } else {
      std::string abbrev = user_format.find("%h") == std::string::npos ? "" : get_abbrev();
      if (!ExpandCommitFormat(user_format, commit, abbrev, date_style, payload)) return false;
      payload.push_back('\n');
    }
  } else {
    // log.mailmap is on by default.
    if (FileExists(workdir + "/.mailmap") || std::strchr(message, '\t')) return false;
    std::string date;
    if (!FormatDate(author->when, date_style, date)) return false;
    payload = "commit " + std::string(git_oid_tostr_s(git_commit_id(commit))) +
              "\nAuthor: " + author->name + " <" + author->email + ">\nDate:   " + date + "\n\n";
    std::string body;
    for (const std::string& line : Split(message, '\n')) {
      size_t len = line.size();
      while (len && std::isspace(static_cast<unsigned char>(line[len - 1]))) --len;
      if (!len && body.empty()) continue;
      body.append("    ").append(line, 0, len).push_back('\n');
    }
    while (!body.empty() && std::isspace(static_cast<unsigned char>(body.back()))) body.pop_back();
    if (body.empty()) return false;
    payload.append(body).push_back('\n');
  }

  if (!no_patch || !raw_paths.empty()) {
    TreePair trees;
    std::vector<std::string> specs;
    if (!PeelToTree(object.get(), trees.new_tree) ||
        !ResolveStatusPathspecs(raw_paths, target_dir, workdir, specs)) {
      return false;
    }
    if (git_commit_parentcount(commit)) {
      git_commit* parent = nullptr;
      if (git_commit_parent(&parent, commit, 0) != 0) return false;
      CommitPtr owned(parent, git_commit_free);
      if (!PeelToTree(reinterpret_cast<git_object*>(parent), trees.old_tree)) return false;
    }
    format.columns = columns;
    std::string diff;
    if (no_patch || !RenderTreeDiff(repo, cfg, workdir, trees, specs, format, diff) ||
        diff.empty()) {
      return false;
    }
    if (separate) payload.push_back('\n');
    payload.append(diff);
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

// Matches a pathspec with `*` and `?`, which also match slashes.
bool MatchesGlob(const std::string& path, const std::string& glob) {
  size_t p = 0, g = 0, star = std::string::npos, retry = 0;
  while (p != path.size()) {
    if (g != glob.size() && glob[g] == '*') {
      star = g++;
      retry = p;
    } else if (g != glob.size() && (glob[g] == '?' || glob[g] == path[p])) {
      ++g;
      ++p;
    } else if (star != std::string::npos) {
      g = star + 1;
      p = ++retry;
    } else {
      return false;
    }
  }
  while (g != glob.size() && glob[g] == '*') ++g;
  return g == glob.size();
}

// `git ls-files [-s] [-z] [--error-unmatch] [PATHSPEC...]` lists the index.
bool HandleLsFiles(Repo* repo, git_config* cfg, const std::string& workdir,
                   const std::string& target_dir, const std::string& cwd_rel,
                   const std::vector<std::string>& args, size_t start, bool allow_nul,
                   const std::string& req_id, std::string& out) {
  bool stage = false, nul = false, error_unmatch = false, after_dashdash = false;
  std::vector<std::string> raw, globs;
  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (!after_dashdash && a == "--") {
      after_dashdash = true;
    } else if (after_dashdash || a.empty() || a[0] != '-') {
      if (a.find_first_of("*?") == std::string::npos) {
        raw.push_back(a);
        continue;
      }
      if (a.find_first_of("[\\") != std::string::npos || a[0] == ':' || IsAbsolutePath(a)) {
        return false;
      }
      for (const std::string& part : Split(a, '/')) {
        if (part.empty() || part == "." || part == "..") return false;
      }
      if (cwd_rel.find_first_of("*?") != std::string::npos) return false;
      globs.push_back(cwd_rel.empty() ? a : cwd_rel + "/" + a);
    } else if (a == "-s" || a == "--stage") {
      stage = true;
    } else if (a == "-z" && allow_nul) {
      nul = true;
    } else if (a == "--error-unmatch") {
      error_unmatch = true;
    } else if (a != "-c" && a != "--cached") {
      return false;
    }
  }
  std::vector<std::string> specs;
  if (!ResolveStatusPathspecs(raw, target_dir, workdir, specs)) return false;
  if (raw.empty() && globs.empty()) specs.push_back(cwd_rel);
  std::unordered_set<std::string> dirs_only;
  for (size_t i = 0; i != raw.size(); ++i) {
    if (raw[i].back() == '/') dirs_only.insert(specs[i]);
  }
  if (!HasPlainDiffRenderConfig(cfg)) return false;  // For core.quotePath.

  repo->GetGitlinks();  // Refreshes the index.
  git_index* index = repo->git_index_ptr();
  std::vector<bool> spec_used(specs.size()), glob_used(globs.size());
  std::vector<std::pair<std::string, const git_index_entry*>> entries;
  const size_t n = git_index_entrycount(index);
#ifdef _WIN32
  const size_t max_entries = n;
#else
  // Git starts quickly here, and shells need longer to read a large reply than Git to list the
  // files. It still has to read the whole index, so the daemon is faster at listing a small part.
  const size_t max_entries = std::max<size_t>(5000, n / 10);
  if (raw.empty() && globs.empty() && cwd_rel.empty() && n > max_entries) return false;
#endif
  for (size_t i = 0; i != n; ++i) {
    const git_index_entry* e = git_index_get_byindex(index, i);
    std::string path = e->path;
    bool matches = false;
    for (size_t k = 0; k != specs.size(); ++k) {
      const std::string& spec = specs[k];
      if (!spec.empty() && (path.compare(0, spec.size(), spec) != 0 ||
                            (path.size() != spec.size() && path[spec.size()] != '/'))) {
        continue;
      }
      // `file/` doesn't match a file.
      if (path.size() == spec.size() && dirs_only.count(spec)) return false;
      matches = true;
      spec_used[k] = true;
    }
    for (size_t k = 0; k != globs.size(); ++k) {
      if (!MatchesGlob(path, globs[k])) continue;
      matches = true;
      glob_used[k] = true;
    }
    if (!matches) continue;
    if (GIT_INDEX_ENTRY_STAGE(e) != 0 || !IsPlainAsciiPath(path)) return false;
    if (entries.size() == max_entries) return false;
    entries.emplace_back(std::move(path), e);
  }
  // With core.ignoreCase, libgit2 sorts differently.
  if (!IsCaseSensitive(index)) std::sort(entries.begin(), entries.end());
  std::string payload;
  for (const auto& entry : entries) {
    const std::string& path = entry.first;
    const git_index_entry* e = entry.second;
    if (stage) {
      payload.append(FormatOctalMode(e->mode)).append(" ");
      payload.append(git_oid_tostr_s(&e->id)).append(" 0\t");
    }
    std::string shown = cwd_rel.empty() ? path : ToDisplayPath(cwd_rel, path);
    payload.append(nul ? shown : QuoteIfNeeded(shown, false));
    payload.push_back(nul ? '\0' : '\n');
  }
  if (error_unmatch) {
    for (const std::vector<bool>* used : {&spec_used, &glob_used}) {
      if (std::find(used->begin(), used->end(), false) != used->end()) return false;
    }
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleAdd(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
               const git_oid* head_target, const std::string& workdir, const std::string& cwd_rel,
               const std::vector<std::string>& prefix_args, const std::vector<std::string>& args,
               size_t start, const std::string& req_id, std::string& out) {
  if (args.size() - start != 1) return false;
  const std::string& arg = args[start];
  bool include_untracked = false;
  std::string mode;
  if (arg == "-A" || arg == "--all") {
    include_untracked = true;
    mode = "-A";
  } else if (arg == "-u" || arg == "--update") {
    include_untracked = false;
    mode = "-u";
  } else if (arg == ".") {
    if (!cwd_rel.empty()) return false;
    include_untracked = true;
    mode = "-A";
  } else {
    return false;
  }

  bool scan_subs = FileExists(workdir + "/.gitmodules");
  IndexStats stats =
      repo->GetIndexStats(head_target, cfg, true, true, include_untracked, scan_subs);
  if (stats.num_conflicted > 0) return false;
  std::vector<SubmoduleResult> subs;
  if (scan_subs) {
    subs = ScanSubmodules(opts, cache, repo, workdir, true, false, false, false, false);
  }

  std::set<std::string> paths;
  for (const FileChange& c : stats.changes) {
    if (c.code[0] != 'U' && !(include_untracked && c.code[0] == '?')) continue;
    paths.insert(c.path);
  }
  for (const SubmoduleResult& s : subs) {
    if (s.nested) continue;
    if (s.state == '=' || s.state == '-') continue;
    if (s.state != '+') return false;
    paths.insert(s.path);
  }

  if (paths.empty()) {
    ReplyDone(req_id, 0, "", out);
    return true;
  }
  if (paths.size() > kMaxAddPaths) return false;

  std::vector<std::string> rw;
  if (cwd_rel.empty()) {
    rw = prefix_args;
  } else {
    rw.push_back("-C");
    rw.push_back(workdir);
  }
  rw.push_back("--literal-pathspecs");
  rw.push_back("add");
  rw.push_back(mode);
  rw.push_back("--");
  for (const std::string& p : paths) rw.push_back(p);
  ReplyRewriteKind(req_id, 'R', rw, out);
  return true;
}

bool HandleSubmoduleStatus(const Options& opts, RepoCache& cache, Repo* repo,
                           const std::string& workdir, const std::string& cwd_rel,
                           const std::vector<std::string>& args, size_t start,
                           const std::string& req_id, std::string& out) {
  bool recursive = false;
  for (size_t i = start; i < args.size(); ++i) {
    if (args[i] == "--recursive") {
      recursive = true;
    } else {
      return false;
    }
  }
  std::vector<SubmoduleResult> subs =
      ScanSubmodules(opts, cache, repo, workdir, false, false, recursive, true, false);
  std::vector<const SubmoduleResult*> ordered = SubmodulesInGitOrder(subs);
  std::string payload;
  for (const SubmoduleResult* s : ordered) {
    char prefix = (s->state == '=') ? ' ' : s->state;
    const std::string& oid =
        (s->state == '-' || s->state == 'U' || s->head_oid.empty()) ? s->expected_oid : s->head_oid;
    payload.push_back(prefix);
    payload.append(oid);
    payload.push_back(' ');
    payload.append(ToDisplayPath(cwd_rel, s->path));
    if (s->state == '=' || s->state == '+') {
      if (s->tag.empty()) return false;
      payload.append(" (");
      payload.append(s->tag);
      payload.push_back(')');
    }
    payload.push_back('\n');
  }
  ReplyDone(req_id, 0, payload, out);
  return true;
}

bool HandleSubmoduleForeach(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
                            const std::string& workdir, const std::string& cwd_rel,
                            const std::vector<std::string>& args, size_t start, bool is_alias_sf,
                            bool english, bool allow_writes, bool allow_parallel,
                            bool allow_foreach_all, const std::string& req_id, std::string& out) {
  bool recursive = false;
  bool quiet = false;
  int jobs = -1;  // -1 = not specified, 0 = auto parallel, >0 = explicit jobs
  size_t cmd_start = start;

  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--") {
      cmd_start = i + 1;
      break;
    } else if (a == "--recursive") {
      recursive = true;
      cmd_start = i + 1;
    } else if (a == "--quiet" || a == "-q") {
      quiet = true;
      cmd_start = i + 1;
    } else if (a == "--parallel") {
      jobs = 0;
      cmd_start = i + 1;
    } else if ((a == "-j" || a == "--jobs") && i + 1 < args.size()) {
      int n = 0;
      if (!ParseNonNegInt(args[i + 1], n)) return false;
      jobs = (n == 0) ? 0 : std::min(32, n);
      ++i;
      cmd_start = i + 1;
    } else if (StartsWith(a, "--jobs=")) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(7), n)) return false;
      jobs = (n == 0) ? 0 : std::min(32, n);
      cmd_start = i + 1;
    } else if (StartsWith(a, "-j") && a.size() > 2) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(2), n)) return false;
      jobs = (n == 0) ? 0 : std::min(32, n);
      cmd_start = i + 1;
    } else if (!a.empty() && a[0] == '-') {
      return false;
    } else {
      cmd_start = i;
      break;
    }
  }
  if (cmd_start >= args.size()) return false;

  if (is_alias_sf) {
    RepoHints hints = ComputeHints(cfg, workdir, {});
    if (!HasSetting(hints.settings, "alias.sf", "submodule foreach")) return false;
  }

  size_t cmd_count = args.size() - cmd_start;
  // Direct fast path: `submodule foreach [--quiet] [--recursive] git rev-parse HEAD`
  bool is_rev_parse_head =
      (jobs == -1) &&
      ((cmd_count == 1 && args[cmd_start] == "git rev-parse HEAD") ||
       (cmd_count == 3 && args[cmd_start] == "git" && args[cmd_start + 1] == "rev-parse" &&
        args[cmd_start + 2] == "HEAD"));

  if (is_rev_parse_head) {
    if (!cwd_rel.empty()) return false;
    if (!quiet && !english) return false;
    std::vector<SubmoduleResult> subs =
        ScanSubmodules(opts, cache, repo, workdir, false, false, recursive, false, false);
    std::vector<const SubmoduleResult*> ordered = SubmodulesInGitOrder(subs);
    std::string payload;
    for (const SubmoduleResult* s : ordered) {
      if (s->state == '-') continue;
      if (s->head_oid.empty()) return false;
      if (!quiet) {
        payload.append("Entering '");
        payload.append(s->path);
        payload.append("'\n");
      }
      payload.append(s->head_oid);
      payload.push_back('\n');
    }
    ReplyDone(req_id, 0, payload, out);
    return true;
  }

  if (!allow_writes) return false;
  // Clients with `p` handle parallel foreach (`-j` / `--parallel`); clients with `f` (PowerShell)
  // also execute non-parallel foreach directly via flash-sh / direct spawn.
  int eff_jobs;
  if (jobs >= 0) {
    if (!allow_parallel) return false;
    eff_jobs = jobs;  // 0 means client picks its own default parallel count
  } else if (allow_foreach_all) {
    eff_jobs = 1;
  } else {
    return false;
  }

  std::vector<SubmoduleResult> subs =
      ScanSubmodules(opts, cache, repo, workdir, false, false, recursive, false, false);
  std::vector<const SubmoduleResult*> ordered = SubmodulesInGitOrder(subs);
  std::unordered_set<std::string> all_paths;
  for (const SubmoduleResult& s : subs) all_paths.insert(s.path);

  std::string cwd_prefix = cwd_rel.empty() ? "" : (cwd_rel + "/");
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> name_maps;
  auto get_name_map = [&](const std::string& parent_dir)
      -> const std::unordered_map<std::string, std::string>& {
    auto it = name_maps.find(parent_dir);
    if (it != name_maps.end()) return it->second;
    auto& m = name_maps[parent_dir];
    ConfigMap gm = ReadGitmodules(parent_dir);
    std::string name;
    for (const auto& kv : gm) {
      if (SubmoduleName(kv.first, ".path", name)) m[kv.second] = name;
    }
    return m;
  };

  std::string reply;
  reply.append(req_id);
  reply.push_back(kFieldSep);
  reply.push_back('E');
  reply.push_back(kFieldSep);
  reply.append(std::to_string(eff_jobs));
  reply.push_back(kFieldSep);
  reply.push_back(quiet ? '1' : '0');
  reply.push_back(kFieldSep);
  reply.append(std::to_string(cmd_start));

  for (const SubmoduleResult* s : ordered) {
    if (s->state == '-') continue;
    if (!cwd_prefix.empty() && !StartsWith(s->path, cwd_prefix.c_str())) continue;
    std::string parent_rel = FindParentSubmodule(s->path, all_paths);
    std::string parent_dir = parent_rel.empty() ? workdir : (workdir + "/" + parent_rel);
    std::string sm_path = parent_rel.empty() ? s->path : s->path.substr(parent_rel.size() + 1);
    std::string sub_dir = workdir + "/" + s->path;
    std::string disp = ToDisplayPath(cwd_rel, s->path);
    const auto& nm = get_name_map(parent_dir);
    auto nit = nm.find(sm_path);
    std::string sm_name = (nit != nm.end()) ? nit->second : sm_path;

    auto bad = [](const std::string& v) {
      return v.find(kGroupSep) != std::string::npos || v.find(kFieldSep) != std::string::npos ||
             v.find(kMsgSep) != std::string::npos;
    };
    if (bad(sub_dir) || bad(disp) || bad(parent_dir) || bad(sm_path) || bad(sm_name) ||
        bad(s->expected_oid)) {
      return false;
    }
    reply.push_back(kFieldSep);
    reply.append(sub_dir);
    reply.push_back(kGroupSep);
    reply.append(disp);
    reply.push_back(kGroupSep);
    reply.append(parent_dir);
    reply.push_back(kGroupSep);
    reply.append(sm_path);
    reply.push_back(kGroupSep);
    reply.append(sm_name);
    reply.push_back(kGroupSep);
    reply.append(s->expected_oid);
  }
  reply.push_back(kMsgSep);
  out = std::move(reply);
  return true;
}

// Inspects a repository's effective submodule config + .gitmodules to check whether a plain
// `git checkout -q <oid>` is guaranteed to match `git submodule update`.
struct ParentSubConfig {
  bool ok = false;
  bool has_exclusions = false;
  bool custom_strategy = false;
  std::unordered_map<std::string, std::string> path_to_name;
  ConfigMap values;

  bool AllowsPlainCheckout(const std::string& child_rel) const {
    if (!ok || custom_strategy || has_exclusions) return false;
    auto it = path_to_name.find(child_rel);
    if (it == path_to_name.end()) return false;
    const std::string& name = it->second;
    if (!values.count("submodule." + name + ".url")) return false;
    auto uit = values.find("submodule." + name + ".update");
    return uit == values.end() || uit->second == "checkout";
  }
};

ParentSubConfig LoadParentSubConfig(RepoCache& cache, const std::string& repo_dir,
                                    git_config* existing_cfg = nullptr) {
  ParentSubConfig res;
  git_config* cfg = existing_cfg;
  git_config* owned = nullptr;
  Repo* opened = nullptr;
  if (!cfg) {
    opened = cache.Open(repo_dir, false);
    if (!opened) return res;
    if (git_repository_config_snapshot(&owned, opened->repo()) != 0) return res;
    cfg = owned;
  }
  ON_SCOPE_EXIT(&) {
    if (owned) git_config_free(owned);
#ifdef _WIN32
    if (opened) opened->ReleaseObjectDatabase();
#endif
  };

  auto on_entry = [](const git_config_entry* entry, void* payload) -> int {
    auto* r = static_cast<ParentSubConfig*>(payload);
    if (!entry || !entry->name) return 0;
    std::string key = entry->name;
    std::string val = entry->value ? entry->value : "";
    r->values[key] = val;
    if (key == "submodule.active") {
      if (val != ".") r->has_exclusions = true;
    } else if (EndsWith(key, ".active")) {
      if (ToLowerAscii(val) != "true") r->has_exclusions = true;
    }
    return 0;
  };
  git_config_foreach_match(cfg, "^submodule\\.", on_entry, &res);
  std::string gm_path = repo_dir + "/.gitmodules";
  if (!FileExists(gm_path)) {
    res.custom_strategy = true;
    res.ok = true;
    return res;
  }
  std::string gm_text = ReadSmallFile(gm_path);
  std::string lower_gm = ToLowerAscii(gm_text);
  // Conservative check for any `update =` line in .gitmodules (same rule as ProfileGit.cs).
  size_t pos = 0;
  while ((pos = lower_gm.find("update", pos)) != std::string::npos) {
    bool word_before = (pos == 0 || !std::isalnum(static_cast<unsigned char>(lower_gm[pos - 1])));
    size_t after = pos + 6;
    if (word_before) {
      while (after < lower_gm.size() && (lower_gm[after] == ' ' || lower_gm[after] == '\t')) {
        ++after;
      }
      if (after < lower_gm.size() && lower_gm[after] == '=') {
        res.custom_strategy = true;
        break;
      }
    }
    pos += 6;
  }
  ConfigMap gm = ReadGitmodules(repo_dir);
  std::string name;
  for (const auto& kv : gm) {
    if (SubmoduleName(kv.first, ".path", name)) res.path_to_name[kv.second] = name;
  }
  res.ok = true;
  return res;
}

bool HandleSubmoduleUpdate(const Options& opts, RepoCache& cache, Repo* repo, git_config* cfg,
                           const std::string& workdir, const std::string& cwd_rel,
                           const std::vector<std::string>& prefix_args,
                           const std::vector<std::string>& args, size_t start, bool is_alias_su,
                           bool allow_writes, bool allow_parallel, bool allow_checkout_plan,
                           bool force_helper, bool literal_pathspecs_env, const std::string& req_id,
                           std::string& out) {
  if (!allow_writes || !cwd_rel.empty()) return false;
  bool init = is_alias_su;
  bool recursive = is_alias_su;
  bool quiet = false;
  int jobs = 0;
  std::vector<std::string> update_opts;
  if (is_alias_su) {
    update_opts.push_back("--init");
    update_opts.push_back("--recursive");
  }
  for (size_t i = start; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--init" || a == "-i") {
      init = true;
      update_opts.push_back("--init");
    } else if (a == "--recursive") {
      recursive = true;
      update_opts.push_back("--recursive");
    } else if (a == "--quiet" || a == "-q") {
      quiet = true;
      update_opts.push_back(a);
    } else if (a == "--no-fetch" || a == "-N" || a == "--checkout") {
      update_opts.push_back(a);
    } else if ((a == "-j" || a == "--jobs") && i + 1 < args.size()) {
      int n = 0;
      if (!ParseNonNegInt(args[i + 1], n)) return false;
      jobs = n;
      ++i;
    } else if (StartsWith(a, "--jobs=")) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(7), n)) return false;
      jobs = n;
    } else if (StartsWith(a, "-j") && a.size() > 2) {
      int n = 0;
      if (!ParseNonNegInt(a.substr(2), n)) return false;
      jobs = n;
    } else {
      return false;
    }
  }

  RepoHints hints = ComputeHints(cfg, workdir, {});
  if (is_alias_su && !HasSetting(hints.settings, "alias.su", "submodule update --init --recursive")) {
    return false;
  }

  std::vector<SubmoduleResult> subs =
      ScanSubmodules(opts, cache, repo, workdir, false, false, recursive, false, false);
  std::vector<std::string> changed;
  std::unordered_set<std::string> all_paths;
  for (const SubmoduleResult& s : subs) {
    all_paths.insert(s.path);
    if (s.state == '=' || (s.state == '-' && !init)) continue;
    if (s.state != '+' && s.state != '-') return false;
    changed.push_back(s.path);
  }
  if (changed.empty()) {
    ReplyDone(req_id, 0, "", out);
    return true;
  }

  // PowerShell path (`u` / `h` flags): return direct parallel checkouts (`U`) for ready `+`
  // submodules (unless `h` forces skipping the wave), or `submodule--helper update` (`H`) for
  // remaining / init / custom-strategy submodules.
  if (allow_checkout_plan || force_helper) {
    std::unordered_set<std::string> outdated(changed.begin(), changed.end());
    std::unordered_map<std::string, ParentSubConfig> configs;
    configs[""] = LoadParentSubConfig(cache, workdir, cfg);
    if (!configs[""].ok) return false;

    if (allow_checkout_plan && !force_helper) {
      auto get_cfg = [&](const std::string& parent_rel) -> const ParentSubConfig& {
        auto it = configs.find(parent_rel);
        if (it != configs.end()) return it->second;
        configs[parent_rel] = LoadParentSubConfig(cache, workdir + "/" + parent_rel);
        return configs[parent_rel];
      };

      auto can_checkout = [&](std::string p) -> bool {
        while (true) {
          std::string parent = FindParentSubmodule(p, all_paths);
          if (outdated.count(parent)) return false;
          const ParentSubConfig& pc = get_cfg(parent);
          std::string child = parent.empty() ? p : p.substr(parent.size() + 1);
          if (!pc.AllowsPlainCheckout(child)) return false;
          if (parent.empty()) return true;
          p = parent;
        }
      };

      std::vector<std::pair<std::string, std::string>> ready;
      for (const SubmoduleResult& s : subs) {
        if (s.state == '+' && can_checkout(s.path)) {
          ready.emplace_back(s.path, s.expected_oid);
        }
      }
      if (!ready.empty()) {
        int eff_jobs = (jobs <= 0) ? 0 : std::min(32, jobs);
        std::string reply;
        reply.append(req_id);
        reply.push_back(kFieldSep);
        reply.push_back('U');
        reply.push_back(kFieldSep);
        reply.append(std::to_string(eff_jobs));
        reply.push_back(kFieldSep);
        reply.push_back(quiet ? '1' : '0');
        reply.push_back(kFieldSep);
        reply.append(workdir);
        for (const auto& pair : ready) {
          if (pair.first.find(kGroupSep) != std::string::npos ||
              pair.first.find(kFieldSep) != std::string::npos ||
              pair.first.find(kMsgSep) != std::string::npos) {
            return false;
          }
          reply.push_back(kFieldSep);
          reply.append(pair.first);
          reply.push_back(kGroupSep);
          reply.append(pair.second);
        }
        reply.push_back(kMsgSep);
        out = std::move(reply);
        return true;
      }
    }

    std::set<std::string> roots;
    for (const std::string& p : changed) roots.insert(OutermostGitlink(p, all_paths));

    std::vector<std::string> rw = prefix_args;
    rw.push_back("submodule--helper");
    rw.push_back("update");
    if (is_alias_su) {
      rw.push_back("--init");
      rw.push_back("--recursive");
    }
    for (size_t i = start; i < args.size(); ++i) rw.push_back(args[i]);
    rw.push_back("--");
    if (roots.size() <= kMaxAddPaths && roots.size() < subs.size() &&
        (!init || !configs[""].has_exclusions) && !literal_pathspecs_env) {
      for (const std::string& r : roots) rw.push_back(":(literal)" + r);
    }
    ReplyRewriteKind(req_id, 'H', rw, out);
    return true;
  }

  // Standard path (flash-sh / zsh / opencode): check exclusions, then rewrite or parallelize.
  for (const auto& kv : hints.settings) {
    if (kv.first == "submodule.active" && kv.second != ".") return false;
    if (StartsWith(kv.first, "submodule.") && EndsWith(kv.first, ".active")) return false;
  }
  std::set<std::string> roots;
  bool any_uninitialized = false;
  for (const SubmoduleResult& s : subs) {
    if (s.state == '=' || (s.state == '-' && !init)) continue;
    std::string r = OutermostGitlink(s.path, all_paths);
    roots.insert(r);
    if (s.state == '-' && r == s.path) any_uninitialized = true;
  }
  int eff_jobs = (jobs <= 0) ? 8 : std::min(32, jobs);
  if (any_uninitialized) eff_jobs = 1;

  if (eff_jobs == 1 || roots.size() == 1 || !allow_parallel) {
    std::vector<std::string> rw;
    rw.push_back("-C");
    rw.push_back(workdir);
    rw.push_back("--literal-pathspecs");
    rw.push_back("submodule");
    rw.push_back("update");
    for (const std::string& o : update_opts) rw.push_back(o);
    rw.push_back("--");
    for (const std::string& r : roots) rw.push_back(r);
    ReplyRewriteKind(req_id, 'R', rw, out);
    return true;
  }

  std::vector<std::vector<std::string>> cmds;
  cmds.reserve(roots.size());
  for (const std::string& r : roots) {
    std::vector<std::string> cmd;
    cmd.push_back("-C");
    cmd.push_back(workdir);
    cmd.push_back("--literal-pathspecs");
    cmd.push_back("submodule");
    cmd.push_back("update");
    for (const std::string& o : update_opts) cmd.push_back(o);
    cmd.push_back("--");
    cmd.push_back(r);
    cmds.push_back(std::move(cmd));
  }
  ReplyParallel(req_id, eff_jobs, cmds, out);
  return true;
}

// ---------------------------------------------------------------------------
// ::eol helpers
// ---------------------------------------------------------------------------

std::string FileStamp(const std::string& path) {
  Stat st;
  if (!PathStat(path, st)) return {};
  return std::to_string(MTim(st).tv_sec) + ":" + std::to_string(MTim(st).tv_nsec) + ":" +
         std::to_string(st.st_size);
}

enum class EolKind { kNone, kLf, kCrlf };

char ResolveEolCode(const char* text_raw, const char* eol_raw, const char* crlf_raw,
                    EolKind fallback, EolKind text_eol) {
  enum class Mode { kUnset, kSet, kAuto, kUnspecified };
  git_attr_value_t tv = git_attr_value(text_raw);
  git_attr_value_t ev = git_attr_value(eol_raw);
  git_attr_value_t cv = git_attr_value(crlf_raw);

  Mode mode = Mode::kUnspecified;
  if (tv == GIT_ATTR_VALUE_FALSE) {
    mode = Mode::kUnset;
  } else if (tv == GIT_ATTR_VALUE_TRUE) {
    mode = Mode::kSet;
  } else if (tv == GIT_ATTR_VALUE_STRING && text_raw && std::strcmp(text_raw, "auto") == 0) {
    mode = Mode::kAuto;
  } else if (tv == GIT_ATTR_VALUE_STRING) {
    mode = Mode::kUnspecified;
  } else if (cv == GIT_ATTR_VALUE_FALSE) {
    mode = Mode::kUnset;
  } else if (cv == GIT_ATTR_VALUE_TRUE ||
             (cv == GIT_ATTR_VALUE_STRING && crlf_raw && std::strcmp(crlf_raw, "input") == 0)) {
    mode = Mode::kSet;
  }

  if (mode == Mode::kUnset) return 'n';

  EolKind explicit_eol = EolKind::kNone;
  if (ev == GIT_ATTR_VALUE_STRING && eol_raw) {
    if (std::strcmp(eol_raw, "lf") == 0) explicit_eol = EolKind::kLf;
    else if (std::strcmp(eol_raw, "crlf") == 0) explicit_eol = EolKind::kCrlf;
  } else if (tv == GIT_ATTR_VALUE_UNSPECIFIED && cv == GIT_ATTR_VALUE_STRING && crlf_raw &&
             std::strcmp(crlf_raw, "input") == 0) {
    explicit_eol = EolKind::kLf;
  }

  auto encode = [](EolKind k, bool is_auto) -> char {
    if (k == EolKind::kLf) return is_auto ? 'L' : 'l';
    if (k == EolKind::kCrlf) return is_auto ? 'C' : 'c';
    return 'n';
  };

  if (explicit_eol != EolKind::kNone) return encode(explicit_eol, mode == Mode::kAuto);
  if (fallback != EolKind::kNone) return encode(fallback, mode != Mode::kSet);
  if (mode == Mode::kSet || mode == Mode::kAuto) return encode(text_eol, mode == Mode::kAuto);
  return 'n';
}

}  // namespace

std::vector<std::string> ObjectDirs(git_repository* repo) {
  constexpr int kMaxDepth = 6;  // Git and libgit2 ignore alternates nested deeper.
  std::vector<std::string> dirs;
  std::set<std::string> seen;
  auto add = [&](const std::string& base, const std::string& path) {
    std::string dir;
    if (!ResolveDir(base, path, dir)) return;
    std::string key = dir;
#ifdef _WIN32
    for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    if (seen.insert(key).second) dirs.push_back(std::move(dir));
  };
  add(git_repository_commondir(repo), "objects");
  size_t begin = 0;
  for (int depth = 0; depth < kMaxDepth && begin < dirs.size(); ++depth) {
    for (size_t end = dirs.size(); begin < end; ++begin) {
      const std::string base = dirs[begin];
      std::istringstream alternates(ReadSmallFile(base + "/info/alternates"));
      for (std::string line; std::getline(alternates, line);) {
        if (!line.empty() && line[0] != '#') add(base, line);
      }
    }
  }
  return dirs;
}

// ---------------------------------------------------------------------------
// Public entry point: ::git
// ---------------------------------------------------------------------------

void ProcessGitCommand(const Options& opts, RepoCache& cache, const Request& req,
                       std::string& out) {
  // Expected req.extra: [0]=cwd, [1]=flags, [2..]=git argv
  if (req.extra.size() < 3) {
    ReplyFallback(req.id, out);
    return;
  }
  const std::string& cwd = req.extra[0];
  const std::string& flags = req.extra[1];
  bool tty = flags.find('t') != std::string::npos;
  bool english = flags.find('e') != std::string::npos;
  bool allow_writes = flags.find('w') != std::string::npos;
  bool allow_parallel = flags.find('p') != std::string::npos;
  bool allow_checkout_plan = flags.find('u') != std::string::npos;
  bool force_helper = flags.find('h') != std::string::npos;
  bool allow_foreach_all = flags.find('f') != std::string::npos;
  bool allow_nul = flags.find('z') != std::string::npos;
  bool literal_pathspecs_env = flags.find('L') != std::string::npos;
  // Without a terminal, $COLUMNS is all that changes the width of --stat.
  size_t columns = !tty && flags.find('c') != std::string::npos ? 80 : 0;

  std::vector<std::string> args(req.extra.begin() + 2, req.extra.end());

  // Parse leading global git options (-C, -c display overrides, --no-optional-locks, --no-pager).
  std::string target_dir = TrimTrailingSlashes(cwd);
  std::vector<std::string> prefix_args;
  bool display_override = false;
  size_t idx = 0;
  while (idx < args.size()) {
    const std::string& a = args[idx];
    if (a == "--no-optional-locks" || a == "--no-pager") {
      prefix_args.push_back(a);
      ++idx;
    } else if (a == "-C" && idx + 1 < args.size()) {
      if (args[idx + 1].empty() || !ResolveDir(target_dir, args[idx + 1], target_dir)) {
        ReplyFallback(req.id, out);
        return;
      }
      prefix_args.push_back("-C");
      prefix_args.push_back(args[idx + 1]);
      idx += 2;
    } else if (StartsWith(a, "-C") && a.size() > 2) {
      if (!ResolveDir(target_dir, a.substr(2), target_dir)) {
        ReplyFallback(req.id, out);
        return;
      }
      prefix_args.push_back(a);
      ++idx;
    } else if (a == "-c" && idx + 1 < args.size() && IsDisplayOverride(args[idx + 1])) {
      display_override = true;
      prefix_args.push_back(a);
      prefix_args.push_back(args[idx + 1]);
      idx += 2;
    } else if (!a.empty() && a[0] == '-') {
      ReplyFallback(req.id, out);
      return;
    } else {
      break;
    }
  }
  if (idx >= args.size() || !IsDirectory(target_dir)) {
    ReplyFallback(req.id, out);
    return;
  }

  const std::string& subcmd = args[idx];
  size_t rest_start = idx + 1;

  // Bail out quickly before opening any repo if the subcommand isn't one we handle at all.
  bool known = (subcmd == "rev-parse" || subcmd == "branch" || subcmd == "tag" ||
                subcmd == "stash" || subcmd == "log" || subcmd == "status" || subcmd == "s" ||
                subcmd == "diff" || subcmd == "diff-files" || subcmd == "diff-index" ||
                subcmd == "add" || subcmd == "submodule" || subcmd == "su" || subcmd == "sf" ||
                subcmd == "commit" || subcmd == "switch" || subcmd == "checkout" ||
                subcmd == "describe" || subcmd == "show" ||
                subcmd == "ls-files");
  if (!known) {
    ReplyFallback(req.id, out);
    return;
  }

  BumpRefreshEpoch();
  Repo* repo = cache.Open(target_dir, false);
  if (!repo) {
    ReplyFallback(req.id, out);
    return;
  }
#ifdef _WIN32
  ON_SCOPE_EXIT(&) { repo->ReleaseObjectDatabase(); };
#endif

  const char* raw_wd = git_repository_workdir(repo->repo());
  if (!raw_wd || !*raw_wd) {
    ReplyFallback(req.id, out);
    return;
  }
  std::string workdir = TrimTrailingSlashes(NormalizeSlashes(raw_wd));
  if (IsInsideDotGit(target_dir, workdir)) {
    ReplyFallback(req.id, out);
    return;
  }
  std::string cwd_rel;
  if (!GetCwdRelative(target_dir, workdir, cwd_rel)) {
    // Symlinked target_dir: resolve target_dir canonically once and re-check.
    std::string canon;
    if (!ResolveDir(target_dir, ".", canon) || IsInsideDotGit(canon, workdir) ||
        !GetCwdRelative(canon, workdir, cwd_rel)) {
      ReplyFallback(req.id, out);
      return;
    }
    target_dir = canon;
  }

  git_config* cfg = nullptr;
  if (git_repository_config_snapshot(&cfg, repo->repo()) != 0) {
    ReplyFallback(req.id, out);
    return;
  }
  ON_SCOPE_EXIT(=) { git_config_free(cfg); };

  git_reference* head = Head(repo->repo());
  if (!head) {
    ReplyFallback(req.id, out);
    return;
  }
  ON_SCOPE_EXIT(=) { git_reference_free(head); };

  const git_oid* head_target = git_reference_target(head);
  std::string branch = LocalBranchName(head);

  RepoHints hints;
  bool hints_ready = false;
  bool handled = false;

  if (!display_override) {
    if (subcmd == "rev-parse") {
      handled =
          HandleRevParse(repo, cfg, head_target, branch, workdir, args, rest_start, req.id, out);
    } else if (subcmd == "branch") {
      handled =
          HandleBranch(repo, cfg, head_target, branch, workdir, args, rest_start, tty, req.id, out);
    } else if (subcmd == "tag") {
      handled = HandleTag(repo, cfg, workdir, args, rest_start, tty, req.id, out);
    } else if (subcmd == "stash") {
      handled = HandleStashList(repo, cfg, workdir, args, rest_start, tty, req.id, out);
    } else if (subcmd == "log") {
      handled =
          HandleLog(repo, cfg, head_target, branch, workdir, args, rest_start, tty, req.id, out);
    } else if (subcmd == "status" || subcmd == "s") {
      handled = HandleStatus(opts, cache, repo, cfg, head, head_target, branch, workdir, target_dir,
                             cwd_rel, args, rest_start, subcmd == "s", tty, english, allow_nul,
                             req.id, out, hints, hints_ready);
    } else if (subcmd == "diff") {
      handled = HandleDiff(opts, cache, repo, cfg, head_target, workdir, target_dir, cwd_rel,
                           prefix_args, args, rest_start, tty, columns, req.id, out, hints, hints_ready);
    } else if (subcmd == "show") {
      handled = HandleShow(repo, cfg, workdir, target_dir, args, rest_start, tty, columns, req.id,
                           out);
    } else if (subcmd == "ls-files" && !literal_pathspecs_env) {
      handled = HandleLsFiles(repo, cfg, workdir, target_dir, cwd_rel, args, rest_start, allow_nul,
                              req.id, out);
    } else if (subcmd == "add" && allow_writes) {
      handled = HandleAdd(opts, cache, repo, cfg, head_target, workdir, cwd_rel, prefix_args, args,
                          rest_start, req.id, out);
    } else if (subcmd == "su") {
      handled = HandleSubmoduleUpdate(opts, cache, repo, cfg, workdir, cwd_rel, prefix_args, args,
                                      rest_start, true, allow_writes, allow_parallel,
                                      allow_checkout_plan, force_helper, literal_pathspecs_env,
                                      req.id, out);
    } else if (subcmd == "sf") {
      handled = HandleSubmoduleForeach(opts, cache, repo, cfg, workdir, cwd_rel, args, rest_start,
                                       true, english, allow_writes, allow_parallel,
                                       allow_foreach_all, req.id, out);
    } else if (subcmd == "submodule") {
      if (rest_start >= args.size()) {
        handled = HandleSubmoduleStatus(opts, cache, repo, workdir, cwd_rel, args, rest_start,
                                        req.id, out);
      } else if (args[rest_start] == "status") {
        handled = HandleSubmoduleStatus(opts, cache, repo, workdir, cwd_rel, args, rest_start + 1,
                                        req.id, out);
      } else if (args[rest_start] == "update") {
        handled = HandleSubmoduleUpdate(opts, cache, repo, cfg, workdir, cwd_rel, prefix_args, args,
                                        rest_start + 1, false, allow_writes, allow_parallel,
                                        allow_checkout_plan, force_helper, literal_pathspecs_env,
                                        req.id, out);
      } else if (args[rest_start] == "foreach") {
        handled = HandleSubmoduleForeach(opts, cache, repo, cfg, workdir, cwd_rel, args,
                                         rest_start + 1, false, english, allow_writes,
                                         allow_parallel, allow_foreach_all, req.id, out);
      }
    }
  }

  if (handled) return;

  if (LooksForChanges(subcmd, args, rest_start, allow_writes)) {
    DoSkipCleanSubmodules(opts, cache, repo, cfg, workdir, prefix_args, args, idx, req.id, out,
                          hints_ready ? &hints : nullptr);
    return;
  }

  ReplyFallback(req.id, out);
}

// ---------------------------------------------------------------------------
// Public entry point: ::eol
// ---------------------------------------------------------------------------

void ProcessEolQuery(RepoCache& cache, const Request& req, std::string& out) {
  auto fail = [&]() {
    out.clear();
    out.append(req.id);
    out.push_back(kFieldSep);
    out.push_back('0');
    out.push_back(kMsgSep);
  };

  // Expected req.extra: [0]=repo_root, [1]=flags ("S" = no system attrs), [2..]=rel paths
  if (req.extra.size() < 2) {
    fail();
    return;
  }
  const std::string& root = req.extra[0];
  const std::string& flags = req.extra[1];
  bool no_system = flags.find('S') != std::string::npos;

  BumpRefreshEpoch();
  Repo* repo = cache.Open(root, false);
  if (!repo) {
    fail();
    return;
  }
#ifdef _WIN32
  ON_SCOPE_EXIT(&) { repo->ReleaseObjectDatabase(); };
#endif

  git_repository* r = repo->repo();
  const char* raw_wd = git_repository_workdir(r);
  if (!raw_wd || !*raw_wd) {
    fail();
    return;
  }
  std::string workdir = TrimTrailingSlashes(NormalizeSlashes(raw_wd));
  std::string gitdir = TrimTrailingSlashes(NormalizeSlashes(git_repository_path(r)));
  std::string commondir = TrimTrailingSlashes(NormalizeSlashes(git_repository_commondir(r)));

  git_config* cfg = nullptr;
  if (git_repository_config_snapshot(&cfg, r) != 0) {
    fail();
    return;
  }
  ON_SCOPE_EXIT(=) { git_config_free(cfg); };

  // Read core.autocrlf, core.eol, core.ignorecase, core.attributesfile.
  EolKind fallback = EolKind::kNone;
  {
    git_config_entry* e = nullptr;
    if (git_config_get_entry(&e, cfg, "core.autocrlf") == 0) {
      std::string v = e->value ? ToLowerAscii(e->value) : "";
      git_config_entry_free(e);
      if (v == "input") {
        fallback = EolKind::kLf;
      } else {
        int b = 0;
        if (git_config_parse_bool(&b, v.c_str()) == 0 && b) fallback = EolKind::kCrlf;
      }
    }
  }
#ifdef _WIN32
  EolKind text_eol = EolKind::kCrlf;
#else
  EolKind text_eol = EolKind::kLf;
#endif
  {
    git_config_entry* e = nullptr;
    if (git_config_get_entry(&e, cfg, "core.eol") == 0) {
      std::string v = e->value ? ToLowerAscii(e->value) : "";
      git_config_entry_free(e);
      if (v == "lf") text_eol = EolKind::kLf;
      else if (v == "crlf") text_eol = EolKind::kCrlf;
    }
  }

  int ignorecase = 0;
  if (git_config_get_bool(&ignorecase, cfg, "core.ignorecase") != 0) {
    ignorecase = 0;
  }
  std::string attrfile;
  {
    git_config_entry* e = nullptr;
    if (git_config_get_entry(&e, cfg, "core.attributesfile") == 0) {
      if (e->value) attrfile = e->value;
      git_config_entry_free(e);
    }
  }

  // Flush libgit2's configmap & attr cache whenever ignorecase, attributesfile, or macro-capable
  // attribute files (root .gitattributes / info/attributes) change.
  Repo::EolCache& ec = repo->eol_cache();
  std::string root_stamp = FileStamp(workdir + "/.gitattributes");
  std::string info_stamp = FileStamp(commondir + "/info/attributes");
  bool config_changed =
      (ec.ignorecase != -1 && (ec.ignorecase != ignorecase || ec.attributesfile != attrfile));
  bool macro_file_changed =
      (ec.ignorecase != -1 &&
       (ec.root_attr_stamp != root_stamp || ec.info_attr_stamp != info_stamp));
  if (config_changed) {
    git_config* live_cfg = nullptr;
    if (git_repository_config(&live_cfg, r) == 0) {
      git_repository_set_config(r, live_cfg);
      git_config_free(live_cfg);
    }
    git_attr_cache_flush(r);
  } else if (macro_file_changed) {
    git_attr_cache_flush(r);
  }
  ec.ignorecase = ignorecase;
  ec.attributesfile = attrfile;
  ec.root_attr_stamp = root_stamp;
  ec.info_attr_stamp = info_stamp;

  // Keep libgit2's index view fresh so deleted-on-disk staged .gitattributes are seen immediately.
  git_index* idx = nullptr;
  if (git_repository_index(&idx, r) == 0) {
    git_index_read(idx, 0);
  }
  ON_SCOPE_EXIT(=) {
    if (idx) git_index_free(idx);
  };

  bool has_shared_index = DirHasPrefixFile(gitdir, "sharedindex.");

  // Check per-directory .gitattributes fallback condition once per unique ancestor dir.
  // 1) Split-index present and working-tree .gitattributes missing -> libgit2 lacks split-index,
  //    so fall back to `git check-attr`.
  // 2) Working-tree .gitattributes exists AND differs from the staged index copy -> libgit2's
  //    FILE_THEN_INDEX reads both sources instead of stopping at the working-tree file, so fall
  //    back to `git check-attr`.
  std::time_t now_sec = std::time(nullptr);
  auto wd_matches_blob = [&](const std::string& path, const git_oid& oid) -> bool {
    git_blob* blob = nullptr;
    if (git_blob_lookup(&blob, r, &oid) != 0) return false;
    ON_SCOPE_EXIT(=) { git_blob_free(blob); };
    const char* bdata = static_cast<const char*>(git_blob_rawcontent(blob));
    size_t bsize = static_cast<size_t>(git_blob_rawsize(blob));
    std::string disk = ReadSmallFile(path, std::max<size_t>(bsize * 2 + 16, 256 * 1024));
    if (disk.size() == bsize && std::memcmp(disk.data(), bdata, bsize) == 0) return true;
    // Account for CRLF checkout of an LF index blob.
    std::string norm;
    norm.reserve(disk.size());
    for (size_t k = 0; k < disk.size(); ++k) {
      if (disk[k] == '\r' && k + 1 < disk.size() && disk[k + 1] == '\n') continue;
      norm.push_back(disk[k]);
    }
    return norm.size() == bsize && std::memcmp(norm.data(), bdata, bsize) == 0;
  };

  std::unordered_map<std::string, bool> dir_needs_fallback;
  auto check_dir = [&](const std::string& rel_dir) -> bool {
    auto it = dir_needs_fallback.find(rel_dir);
    if (it != dir_needs_fallback.end()) return it->second;
    std::string attr_rel = rel_dir.empty() ? ".gitattributes" : (rel_dir + "/.gitattributes");
    std::string attr_full = workdir + "/" + attr_rel;
    Stat st;
    bool on_disk = PathStat(attr_full, st);
    bool need_fb = false;
    if (!on_disk) {
      if (has_shared_index) need_fb = true;
    } else if (idx) {
      const git_index_entry* e = git_index_get_bypath(idx, attr_rel.c_str(), 0);
      if (e) {
        bool stat_diff = static_cast<std::int64_t>(e->file_size) != st.st_size ||
                         static_cast<std::int64_t>(e->mtime.seconds) != MTim(st).tv_sec;
        bool racily_clean = std::llabs(static_cast<long long>(now_sec) -
                                       static_cast<long long>(MTim(st).tv_sec)) <= 2;
        if ((stat_diff || racily_clean) && !wd_matches_blob(attr_full, e->id)) {
          need_fb = true;
        }
      }
    }
    dir_needs_fallback[rel_dir] = need_fb;
    return need_fb;
  };

  uint32_t attr_flags = GIT_ATTR_CHECK_FILE_THEN_INDEX;
  if (no_system) attr_flags |= GIT_ATTR_CHECK_NO_SYSTEM;
  const char* attr_names[3] = {"text", "eol", "crlf"};

  out.clear();
  out.append(req.id);
  out.push_back(kFieldSep);
  out.push_back('1');

  for (size_t i = 2; i < req.extra.size(); ++i) {
    const std::string& rel = req.extra[i];
    out.push_back(kFieldSep);

    bool need_fb = check_dir("");
    if (!need_fb) {
      size_t pos = 0;
      while ((pos = rel.find('/', pos)) != std::string::npos) {
        if (check_dir(rel.substr(0, pos))) {
          need_fb = true;
          break;
        }
        ++pos;
      }
    }
    if (need_fb) {
      out.push_back('?');
      continue;
    }

    const char* vals[3] = {nullptr, nullptr, nullptr};
    if (git_attr_get_many(vals, r, attr_flags, rel.c_str(), 3, attr_names) != 0) {
      out.push_back('?');
      continue;
    }
    out.push_back(ResolveEolCode(vals[0], vals[1], vals[2], fallback, text_eol));
  }
  out.push_back(kMsgSep);
}

}  // namespace gitstatus
