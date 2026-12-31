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

#ifndef ROMKATV_GITSTATUS_REPO_H_
#define ROMKATV_GITSTATUS_REPO_H_

#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <git2.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "git.h"
#include "index.h"
#include "options.h"
#include "string_cmp.h"
#include "tag_db.h"
#include "time.h"

namespace gitstatus {

struct FileChange {
  char code[3];
  std::string path;

  static FileChange Make(const char* c, const char* p) {
    FileChange res;
    res.code[0] = c[0];
    res.code[1] = c[1];
    res.code[2] = '\0';
    res.path = p ? p : "";
    return res;
  }
};

struct Gitlink {
  std::string path;
  git_oid oid;
  bool conflicted = false;
};

struct IndexStats {
  size_t index_size = 0;
  size_t num_staged = 0;
  size_t num_unstaged = 0;
  size_t num_conflicted = 0;
  size_t num_untracked = 0;
  size_t num_staged_new = 0;
  size_t num_staged_deleted = 0;
  size_t num_unstaged_deleted = 0;
  size_t num_skip_worktree = 0;
  size_t num_assume_unchanged = 0;
  std::vector<FileChange> changes;
};

class Repo {
 public:
  explicit Repo(git_repository* repo, Limits lim);
  Repo(Repo&& other) = delete;
  ~Repo();

  git_repository* repo() const { return repo_; }
  git_index* git_index_ptr() const { return git_index_; }

  // One history walk per repository. Only the submodule scanner accesses it,
  // and duplicate Repo pointers are scanned serially.
  struct Description {
    std::string tag_key;
    std::string all_key;
    std::unique_ptr<git_describe_result, decltype(&git_describe_result_free)> result{
        nullptr, git_describe_result_free};
    std::string text;
  };
  Description& description() { return description_; }

  struct EolCache {
    int ignorecase = -1;
    std::string attributesfile;
    std::string root_attr_stamp;
    std::string info_attr_stamp;
  };
  EolCache& eol_cache() { return eol_cache_; }

  // Head can be null, in which case has_staged will be false.
  IndexStats GetIndexStats(const git_oid* head, git_config* cfg, bool collect_paths = false,
                           bool want_unstaged = true, bool want_untracked = true,
                           bool skip_gitlinks = false);

  // Returns gitlink (submodule) entries recorded in the index.
  const std::vector<Gitlink>& GetGitlinks(bool refresh = true);

  // Returns the last tag in lexicographical order whose target is equal to the given, or an
  // empty string. Target can be null, in which case the tag is empty.
  std::future<std::string> GetTagName(const git_oid* target);

  // The number of commits reachable from `to` but not from `from`. Commits are immutable, so the
  // count is reused while both ends stay the same, unless the repository is shallow.
  size_t CountCommits(const git_oid& from, const git_oid& to, bool shallow);

  // Returns the commit message for `id`, reusing the previous result while `id` stays the same.
  const CommitMessage& GetCommitMessage(const git_oid& id);

#ifdef _WIN32
  // Wait for scans before releasing packfile handles and mappings between requests.
  void ReleaseObjectDatabase();
#endif

 private:
  struct CommitCount {
    git_oid from;
    git_oid to;
    size_t count;
  };

  struct Shard {
    bool Contains(Str<> str, StringView path) const;
    std::string start_s;
    std::string end_s;
    size_t start_i;
    size_t end_i;
  };

  void RefreshIndex();
  void UpdateShards();

  int OnDelta(const char* type, const git_diff_delta& d, std::atomic<size_t>& c1, size_t m1,
              const std::atomic<size_t>& c2, size_t m2);

  void StartStagedScan(const git_oid* head);
  void StartDirtyScan(const std::vector<const char*>& paths);
  // Remembers the stat candidates that the completed dirty scan found unchanged.
  void RememberVerified(const std::vector<StatCandidate>& candidates, std::time_t scan_start,
                        size_t index_size);

  void DecInflight();
  void RunAsync(std::function<void()> f);
  void Wait();

  Limits lim_;
  git_repository* const repo_;
  git_index* git_index_ = nullptr;
  std::vector<Shard> shards_;
  git_oid head_ = {};
  bool staged_paths_cached_ = false;
  bool collect_staged_paths_ = false;
  bool collect_dirty_paths_ = false;
  std::mutex staged_changes_mutex_;
  std::vector<FileChange> staged_changes_;
  bool gitlinks_cached_ = false;
  std::vector<Gitlink> gitlinks_;
  TagDb tag_db_;
  Description description_;
  EolCache eol_cache_;
  // The most recent counts: ahead and behind of the upstream and the push remote.
  std::vector<CommitCount> commit_counts_;
  git_oid commit_msg_id_ = {};
  bool has_commit_msg_ = false;
  CommitMessage commit_msg_;

  std::unique_ptr<Index> index_;
  std::unique_ptr<Index> prev_index_;
  VerifiedFiles verified_;

  // Paths of the unstaged changes found by the current dirty scan.
  std::mutex reported_mutex_;
  std::vector<std::string> reported_;
  std::vector<FileChange> dirty_changes_;
  // Set when the dirty scan may have skipped changes, such as after reaching a limit.
  std::atomic<bool> dirty_scan_partial_{false};

  std::mutex mutex_;
  std::condition_variable cv_;
  std::atomic<size_t> inflight_{0};
  std::atomic<bool> error_{false};
  std::atomic<size_t> staged_{0};
  std::atomic<size_t> unstaged_{0};
  std::atomic<size_t> conflicted_{0};
  std::atomic<size_t> untracked_{0};
  std::atomic<size_t> staged_new_{0};
  std::atomic<size_t> staged_deleted_{0};
  std::atomic<size_t> unstaged_deleted_{0};
  std::atomic<size_t> skip_worktree_{0};
  std::atomic<size_t> assume_unchanged_{0};
  std::atomic<Tribool> untracked_cache_{Tribool::kUnknown};
};

}  // namespace gitstatus

#endif  // ROMKATV_GITSTATUS_REPO_H_
