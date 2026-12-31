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

#ifndef ROMKATV_GITSTATUS_FSMONITOR_H_
#define ROMKATV_GITSTATUS_FSMONITOR_H_

#ifndef _WIN32

#include <functional>
#include <string>

#include "string_view.h"

namespace gitstatus {

// Queries Git's built-in `fsmonitor--daemon` over its Unix domain socket (`.git/fsmonitor--daemon.ipc`)
// using Git's simple-ipc pkt-line protocol. On a non-trivial reply, calls `on_change(rel_path)` for
// each changed path since the previous token.
class FsMonitor {
 public:
  // Connects to `ipc_path` and queries changes since the saved token (or "0" on the first call).
  // Returns false if the daemon is unreachable or returned an invalid/oversized response (in which
  // case the saved token is cleared and the caller must fall back to a full scan).
  // When returning true:
  //   - `trivial` is set to true if the daemon replied with "/" (first query, restart, or overflow),
  //     meaning the caller must rescan every directory.
  //   - Otherwise `on_change` was called for each changed repo-relative path.
  bool ReadChanges(const std::string& ipc_path, bool& trivial,
                   const std::function<void(StringView)>& on_change);

  void Reset() { token_.clear(); }
  bool HasToken() const { return !token_.empty(); }

 private:
  std::string token_;
};

}  // namespace gitstatus

#endif  // !_WIN32

#endif  // ROMKATV_GITSTATUS_FSMONITOR_H_
