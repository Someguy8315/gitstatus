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

#ifdef _WIN32

#include <functional>
#include <string>

#include "options.h"
#include "repo_cache.h"
#include "request.h"

namespace gitstatus {

using RequestHandler = std::function<void(Request, std::string& response, bool& shutdown)>;

// Serves gitstatusd requests over the Windows named pipe in opts.pipe_name.
// Returns 0 on clean exit (including when another instance already owns the pipe), non-zero on
// fatal startup error.
int RunPipeServer(const Options& opts, RepoCache& cache, RequestHandler handler);

}  // namespace gitstatus

#endif  // _WIN32

#endif  // ROMKATV_GITSTATUS_PIPE_SERVER_H_
