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

#include "request.h"

#ifdef _WIN32
#include <io.h>
#include <windows.h>

#include <chrono>
#include <thread>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>

#include "check.h"
#include "logging.h"
#include "print.h"
#include "serialization.h"

namespace gitstatus {

namespace {

#ifndef _WIN32
bool IsLockedFd(int fd) {
  CHECK(fd >= 0);
  struct flock flock = {};
  flock.l_type = F_RDLCK;
  flock.l_whence = SEEK_SET;
  CHECK(fcntl(fd, F_GETLK, &flock) != -1) << Errno();
  return flock.l_type != F_UNLCK;
}
#endif

}  // namespace

Request ParseRequest(const std::string& s) {
  Request res;
  auto begin = s.begin(), end = s.end(), sep = std::find(begin, end, kFieldSep);
  VERIFY(sep != end) << "Malformed request: " << s;
  res.id.assign(begin, sep);

  begin = sep + 1;
  sep = std::find(begin, end, kFieldSep);
  // Control commands start with "::" (e.g. "::ping", "::shutdown") and are never gitdirs.
  if (begin != sep && *begin == ':' && (begin + 1 == sep || begin[1] != ':')) {
    res.from_dotgit = true;
    ++begin;
  }
  res.dir.assign(begin, sep);
#ifdef _WIN32
  std::replace(res.dir.begin(), res.dir.end(), '\\', '/');
#endif
  if (sep == end) return res;

  if (res.dir == "::git" || res.dir == "::eol") {
    while (sep != end) {
      begin = sep + 1;
      sep = std::find(begin, end, kFieldSep);
      res.extra.emplace_back(begin, sep);
    }
#ifdef _WIN32
    if (!res.extra.empty()) {
      std::replace(res.extra[0].begin(), res.extra[0].end(), '\\', '/');
    }
#endif
    return res;
  }

  begin = sep + 1;
  sep = std::find(begin, end, kFieldSep);
  VERIFY(begin + 1 == sep && (*begin == '0' || *begin == '1')) << "Malformed request: " << s;
  res.diff = *begin == '0';
  if (sep == end) return res;

  begin = sep + 1;
  VERIFY(std::find(begin, end, kFieldSep) == end) << "Malformed request: " << s;
  for (auto it = begin; it != end; ++it) {
    switch (*it) {
      case 'p':
        res.paths = true;
        break;
      case 's':
        res.submodules = true;
        break;
      case 'r':
        res.submodules = true;
        res.recursive_submodules = true;
        break;
      case 'd':
        res.describe_submodules = true;
        break;
      case 'b':
        res.branches = true;
        break;
      case 't':
        res.tags = true;
        break;
      case 'h':
        res.stashes = true;
        break;
      case 'c':
        res.hints = true;
        break;
      case 'l':
      case 'L': {
        res.log_decorate = (*it == 'L');
        size_t n = 0;
        bool has_digits = false;
        while (it + 1 != end && it[1] >= '0' && it[1] <= '9') {
          ++it;
          has_digits = true;
          if (n < 1000) n = n * 10 + static_cast<size_t>(*it - '0');
        }
        res.log_count = has_digits ? std::min<size_t>(std::max<size_t>(n, 1), 200) : 20;
        break;
      }
      default:
        VERIFY(false) << "Malformed request flag: " << s;
    }
  }
  return res;
}

bool IsProcessAlive(int pid) {
#ifdef _WIN32
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!h) return false;
  DWORD res = WaitForSingleObject(h, 0);
  CHECK(CloseHandle(h)) << GetLastError();
  return res == WAIT_TIMEOUT;
#else
  return !kill(pid, 0);
#endif
}

std::ostream& operator<<(std::ostream& strm, const Request& req) {
  strm << Print(req.id) << " for " << Print(req.dir);
  if (req.from_dotgit) strm << " [from-dotgit]";
  if (!req.diff) strm << " [no-diff]";
  if (req.paths) strm << " [paths]";
  if (req.recursive_submodules) {
    strm << " [submodules=recursive]";
  } else if (req.submodules) {
    strm << " [submodules]";
  }
  return strm;
}

RequestReader::RequestReader(int fd, int lock_fd, int parent_pid)
    : fd_(fd), lock_fd_(lock_fd), parent_pid_(parent_pid) {
  CHECK(fd != lock_fd);
#ifdef _WIN32
  CHECK(lock_fd < 0);
  HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  std::thread([this, h] {
    char buf[4096];
    DWORD n;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n) {
      std::unique_lock<std::mutex> lock(mutex_);
      input_.append(buf, n);
      cv_.notify_one();
    }
    std::unique_lock<std::mutex> lock(mutex_);
    eof_ = true;
    cv_.notify_one();
  }).detach();
#endif
}

int RequestReader::Read(char* buf, int size) {
#ifdef _WIN32
  std::unique_lock<std::mutex> lock(mutex_);
  if (!cv_.wait_for(lock, std::chrono::seconds(1), [&] { return eof_ || !input_.empty(); })) {
    return -1;
  }
  int n = std::min(size, static_cast<int>(input_.size()));
  input_.copy(buf, n);
  input_.erase(0, n);
  return n;
#else
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(fd_, &fds);
  struct timeval timeout = {.tv_sec = 1};

  int n;
  CHECK((n = select(fd_ + 1, &fds, NULL, NULL, &timeout)) >= 0) << Errno();
  if (n == 0) return -1;
  CHECK((n = read(fd_, buf, size)) >= 0) << Errno();
  return n;
#endif
}

bool RequestReader::ReadRequest(Request& req) {
  auto eol = std::find(read_.begin(), read_.end(), kMsgSep);
  if (eol != read_.end()) {
    std::string msg(read_.begin(), eol);
    read_.erase(read_.begin(), eol + 1);
    req = ParseRequest(msg);
    return true;
  }

  char buf[256];
  while (true) {
    int n = Read(buf, sizeof(buf));
    if (n < 0) {
#ifndef _WIN32
      if (lock_fd_ >= 0 && !IsLockedFd(lock_fd_)) {
        LOG(INFO) << "Lock on fd " << lock_fd_ << " is gone. Exiting.";
        std::exit(0);
      }
#endif
      if (parent_pid_ >= 0 && !IsProcessAlive(parent_pid_)) {
        LOG(INFO) << "Parent process " << parent_pid_ << " is gone. Exiting.";
        std::exit(0);
      }
      req = {};
      return false;
    }

    if (n == 0) {
      LOG(INFO) << "EOF. Exiting.";
      std::exit(0);
    }
    read_.insert(read_.end(), buf, buf + n);
    int eol = std::find(buf, buf + n, kMsgSep) - buf;
    if (eol != n) {
      std::string msg(read_.begin(), read_.end() - (n - eol));
      read_.erase(read_.begin(), read_.begin() + msg.size() + 1);
      req = ParseRequest(msg);
      return true;
    }
  }
}

}  // namespace gitstatus
