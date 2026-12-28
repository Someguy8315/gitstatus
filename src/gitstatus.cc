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
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstddef>
#include <future>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <git2.h>

#include "check.h"
#include "dir.h"
#include "git.h"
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

struct SubmoduleResult {
  std::string path;
  char state = '-';
  std::string expected_oid;
  std::string head_oid;
  std::string branch;
  std::string tag;
  std::string action;
  size_t staged = 0;
  size_t unstaged = 0;
  size_t conflicted = 0;
  size_t untracked = 0;
};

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

void CollectSubmoduleTasks(RepoCache& cache, Repo* parent, const std::string& parent_workdir,
                           const std::string& prefix, bool parent_refreshed, bool recursive,
                           int depth, std::unordered_set<Repo*>& visited,
                           std::vector<SubmoduleTask>& out) {
  constexpr int kMaxSubmoduleDepth = 16;
  if (depth >= kMaxSubmoduleDepth) return;
  const std::vector<Gitlink>& links = parent->GetGitlinks(!parent_refreshed);
  for (const Gitlink& link : links) {
    std::string rel = prefix.empty() ? link.path : prefix + "/" + link.path;
    std::string sub_dir = parent_workdir + "/" + link.path;
    Repo* sub_repo = nullptr;
    if (DotGitExists(sub_dir)) {
      try {
        Repo* opened = cache.Open(sub_dir, false);
        if (opened && opened != parent) sub_repo = opened;
      } catch (const Exception&) {
        sub_repo = nullptr;
      }
    }
    out.push_back({rel, link.oid, link.conflicted, sub_repo});
    if (recursive && sub_repo && visited.insert(sub_repo).second) {
      StringView sub_wd(git_repository_workdir(sub_repo->repo()));
      if (sub_wd.len > 1 && sub_wd.ptr[sub_wd.len - 1] == '/') --sub_wd.len;
      if (sub_wd.len > 0) {
        CollectSubmoduleTasks(cache, sub_repo, std::string(sub_wd.ptr, sub_wd.len), rel, false,
                              true, depth + 1, visited, out);
      }
    }
  }
}

SubmoduleResult ScanSubmodule(const SubmoduleTask& task, bool diff) {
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
    std::future<std::string> tag = task.repo->GetTagName(head_target);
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
      IndexStats sub_stats = task.repo->GetIndexStats(head_target, cfg, false);
      res.staged = sub_stats.num_staged;
      res.unstaged = sub_stats.num_unstaged;
      res.conflicted = sub_stats.num_conflicted;
      res.untracked = sub_stats.num_untracked;
    }

    res.tag = tag.get();
  } catch (const Exception&) {
    if (!task.conflicted) res.state = '-';
  }
  return res;
}

std::vector<SubmoduleResult> ScanSubmodules(const Options& opts, RepoCache& cache, Repo* root,
                                            StringView root_workdir, bool root_refreshed,
                                            bool diff, bool recursive) {
  std::vector<SubmoduleTask> tasks;
  std::unordered_set<Repo*> visited;
  visited.insert(root);
  CollectSubmoduleTasks(cache, root, std::string(root_workdir.ptr, root_workdir.len), "",
                        root_refreshed, recursive, 0, visited, tasks);

  std::vector<SubmoduleResult> results(tasks.size());
  size_t initialized = 0;
  for (const SubmoduleTask& t : tasks) {
    if (t.repo) ++initialized;
  }

  if (initialized <= 1 || opts.num_threads <= 1) {
    for (size_t i = 0; i != tasks.size(); ++i) {
      results[i] = ScanSubmodule(tasks[i], diff);
    }
  } else {
    // Use a separate outer pool so inner GlobalThreadPool() calls in GetIndexStats/GetTagName
    // can never deadlock. Run duplicate Repo* pointers (if any) serially.
    ThreadPool* pool = SubmoduleThreadPool(opts.num_threads);
    std::unordered_set<Repo*> scheduled_repos;
    std::vector<size_t> serial_indices;
    for (size_t i = 0; i != tasks.size(); ++i) {
      if (!tasks[i].repo || !scheduled_repos.insert(tasks[i].repo).second) {
        serial_indices.push_back(i);
        continue;
      }
      pool->Schedule([&, i]() { results[i] = ScanSubmodule(tasks[i], diff); });
    }
    pool->Wait();
    for (size_t i : serial_indices) {
      results[i] = ScanSubmodule(tasks[i], diff);
    }
  }

  std::sort(results.begin(), results.end(),
            [](const SubmoduleResult& a, const SubmoduleResult& b) { return a.path < b.path; });
  return results;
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

  ResponseWriter resp(req.id, output);
  // Finish background work and release Windows packfiles before the client can run Git again.
  bool success = false;
  ON_SCOPE_EXIT(&) {
    if (success) resp.Dump("with git status");
  };

  // Read config files and the HEAD tree for submodules once per request, not on every lookup.
  static int refresh_epoch = 0;
  git_libgit2_opts(GIT_OPT_SET_REFRESH_EPOCH, ++refresh_epoch);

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
  if (req.paths || req.submodules) {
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
  if (req.submodules) {
    std::vector<SubmoduleResult> subs = ScanSubmodules(
        opts, cache, repo, workdir, req.diff, req.diff, req.recursive_submodules);
    resp.BeginField();
    for (size_t i = 0; i != subs.size(); ++i) {
      const SubmoduleResult& s = subs[i];
      if (i) resp.AppendRaw('\n');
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
  git_libgit2_opts(GIT_OPT_ENABLE_STRICT_HASH_VERIFICATION, 0);
  git_libgit2_opts(GIT_OPT_DISABLE_INDEX_CHECKSUM_VERIFICATION, 1);
  git_libgit2_opts(GIT_OPT_DISABLE_INDEX_FILEPATH_VALIDATION, 1);
  git_libgit2_opts(GIT_OPT_DISABLE_READNG_PACKED_TAGS, 1);

#ifdef _WIN32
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
#endif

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
