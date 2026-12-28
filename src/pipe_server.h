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

#ifndef ROMKATV_GITSTATUS_PIPE_SERVER_H_
#define ROMKATV_GITSTATUS_PIPE_SERVER_H_

#include <functional>
#include <string>

#include "options.h"
#include "repo_cache.h"
#include "request.h"

namespace gitstatus {

using RequestHandler = std::function<void(Request, std::string& response, bool& shutdown)>;

// Serves gitstatusd requests over opts.pipe_name: a named pipe on Windows and a Unix domain socket
// elsewhere (see SocketPath). Returns 0 on clean exit (including when another instance already
// owns the pipe), non-zero on fatal startup error.
int RunPipeServer(const Options& opts, RepoCache& cache, RequestHandler handler);

#ifndef _WIN32
// The socket for --pipe=name: name itself if it contains a slash, otherwise name in
// $XDG_RUNTIME_DIR, or in /tmp/gitstatusd-<uid> without a usable runtime directory.
std::string SocketPath(const std::string& name);
#endif

}  // namespace gitstatus

#endif  // ROMKATV_GITSTATUS_PIPE_SERVER_H_
