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

#ifndef _WIN32

#include "fsmonitor.h"

#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "logging.h"
#include "scope_guard.h"

namespace gitstatus {
namespace {

constexpr size_t kMaxResponseBytes = 4 * 1024 * 1024;

bool WriteAll(int fd, const char* data, size_t len) {
  size_t written = 0;
  while (written < len) {
#ifdef MSG_NOSIGNAL
    ssize_t n = send(fd, data + written, len - written, MSG_NOSIGNAL);
#else
    ssize_t n = write(fd, data + written, len - written);
#endif
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    written += static_cast<size_t>(n);
  }
  return true;
}

bool ReadExact(int fd, char* dst, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = read(fd, dst + got, len - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

int HexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool ParsePktLen(const char hdr[4], size_t& out) {
  size_t v = 0;
  for (int i = 0; i != 4; ++i) {
    int d = HexVal(hdr[i]);
    if (d < 0) return false;
    v = (v << 4) | static_cast<size_t>(d);
  }
  out = v;
  return true;
}

}  // namespace

bool FsMonitor::ReadChanges(const std::string& ipc_path, bool& trivial,
                            const std::function<void(StringView)>& on_change) {
  trivial = true;
  if (ipc_path.empty()) {
    token_.clear();
    return false;
  }

  struct sockaddr_un addr = {};
  if (ipc_path.size() >= sizeof(addr.sun_path)) {
    token_.clear();
    return false;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, ipc_path.data(), ipc_path.size() + 1);

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    token_.clear();
    return false;
  }
  ON_SCOPE_EXIT(=) { close(fd); };

#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    token_.clear();
    return false;
  }

  const std::string& tok = token_.empty() ? std::string("0") : token_;
  if (tok.size() > 65516) {
    token_.clear();
    return false;
  }
  char hdr[5];
  std::snprintf(hdr, sizeof(hdr), "%04x", static_cast<unsigned>(tok.size() + 4));
  std::string req;
  req.reserve(8 + tok.size());
  req.append(hdr, 4);
  req.append(tok);
  req.append("0000", 4);

  if (!WriteAll(fd, req.data(), req.size())) {
    token_.clear();
    return false;
  }

  std::string buf;
  while (true) {
    char len_hdr[4];
    if (!ReadExact(fd, len_hdr, 4)) {
      token_.clear();
      return false;
    }
    size_t pkt_len = 0;
    if (!ParsePktLen(len_hdr, pkt_len)) {
      token_.clear();
      return false;
    }
    if (pkt_len == 0) break;  // Flush packet "0000".
    if (pkt_len < 4) {
      token_.clear();
      return false;
    }
    size_t payload_len = pkt_len - 4;
    if (payload_len == 0) continue;
    if (buf.size() + payload_len > kMaxResponseBytes) {
      LOG(INFO) << "fsmonitor response exceeded cap; falling back to full scan";
      token_.clear();
      return false;
    }
    size_t old_size = buf.size();
    buf.resize(old_size + payload_len);
    if (!ReadExact(fd, &buf[old_size], payload_len)) {
      token_.clear();
      return false;
    }
  }

  size_t nul = buf.find('\0');
  if (nul == std::string::npos || nul == 0) {
    token_.clear();
    return false;
  }
  std::string new_token(buf.data(), nul);
  const bool had_token = !token_.empty();
  token_ = std::move(new_token);

  if (!had_token) {
    trivial = true;
    return true;
  }

  trivial = false;
  size_t pos = nul + 1;
  while (pos < buf.size()) {
    size_t next = buf.find('\0', pos);
    if (next == std::string::npos) next = buf.size();
    size_t len = next - pos;
    if (len == 0) break;
    if (len == 1 && buf[pos] == '/') {
      trivial = true;
      return true;
    }
    on_change(StringView(buf.data() + pos, len));
    pos = next + 1;
  }

  return true;
}

}  // namespace gitstatus

#endif  // !_WIN32
