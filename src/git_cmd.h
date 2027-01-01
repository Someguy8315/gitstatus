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

#ifndef ROMKATV_GITSTATUS_GIT_CMD_H_
#define ROMKATV_GITSTATUS_GIT_CMD_H_

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include <git2.h>

#include "options.h"
#include "repo_cache.h"
#include "request.h"
#include "string_view.h"

namespace gitstatus {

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
  bool nested = false;  // Set only by scans for changes.
};

using ConfigMap = std::map<std::string, std::string>;

struct RepoHints {
  std::vector<std::string> clean_submodules;
  ConfigMap settings;
};

void BumpRefreshEpoch();

std::vector<SubmoduleResult> ScanSubmodules(const Options& opts, RepoCache& cache, Repo* root,
                                            StringView root_workdir, bool root_refreshed,
                                            bool diff, bool recursive, bool describe,
                                            bool need_tags = true, bool want_untracked = true);

ConfigMap ReadConfig(git_config* cfg, const char* regexp);
ConfigMap ReadGitmodules(const std::string& dir);
bool SubmoduleName(const std::string& key, const char* suffix, std::string& name);
// The settings that change the output of commands, without those in .gitmodules.
ConfigMap ReadOutputSettings(git_config* cfg);
RepoHints ComputeHints(git_config* cfg, const std::string& workdir,
                       const std::vector<SubmoduleResult>& subs);

// The repository's object directory followed by its alternates, direct and nested, without duplicates.
std::vector<std::string> ObjectDirs(git_repository* repo);
unsigned AbbrevWidth(git_repository* repo, git_config* cfg);
std::string ShortOid(git_odb* odb, const git_oid& oid, size_t len);
std::string CommitSubject(const char* message);

// Handles a "::git" control request. Writes the complete framed reply (ending with kMsgSep) to out.
void ProcessGitCommand(const Options& opts, RepoCache& cache, const Request& req,
                       std::string& out);

// Handles a "::eol" control request. Writes the complete framed reply (ending with kMsgSep) to out.
void ProcessEolQuery(RepoCache& cache, const Request& req, std::string& out);

}  // namespace gitstatus

#endif  // ROMKATV_GITSTATUS_GIT_CMD_H_
