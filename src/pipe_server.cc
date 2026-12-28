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

#ifdef _WIN32

#include "pipe_server.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "check.h"
#include "logging.h"
#include "print.h"
#include "scope_guard.h"
#include "serialization.h"
#include "time.h"

namespace gitstatus {

namespace {

constexpr DWORD kPipeBufferSize = 64 * 1024;
constexpr int kMaxConcurrentClients = 64;

std::wstring ToWidePipeName(const std::string& raw) {
  std::string full = raw;
  const char* prefix = "\\\\.\\pipe\\";
  if (full.compare(0, 9, prefix) != 0) full = prefix + full;
  int len = MultiByteToWideChar(CP_UTF8, 0, full.data(), static_cast<int>(full.size()), nullptr, 0);
  if (len <= 0) return L"";
  std::wstring res(len, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, full.data(), static_cast<int>(full.size()), &res[0], len);
  return res;
}

HANDLE CreatePipeInstance(const std::wstring& name, bool first) {
  DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
  if (first) open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
  return CreateNamedPipeW(
      name.c_str(), open_mode,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      PIPE_UNLIMITED_INSTANCES, kPipeBufferSize, kPipeBufferSize, 0, nullptr);
}

bool WriteAllOverlapped(HANDLE pipe, HANDLE event, HANDLE stop_event, const std::string& data) {
  size_t written = 0;
  while (written < data.size()) {
    ResetEvent(event);
    OVERLAPPED ov = {};
    ov.hEvent = event;
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - written, 64 * 1024));
    DWORD n = 0;
    if (!WriteFile(pipe, data.data() + written, chunk, &n, &ov)) {
      DWORD err = GetLastError();
      if (err != ERROR_IO_PENDING) return false;
      HANDLE wait_handles[2] = {event, stop_event};
      DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, 5000);
      if (w != WAIT_OBJECT_0) {
        CancelIo(pipe);
        DWORD dummy = 0;
        GetOverlappedResult(pipe, &ov, &dummy, TRUE);
        return false;
      }
      if (!GetOverlappedResult(pipe, &ov, &n, FALSE)) return false;
    }
    if (n == 0) return false;
    written += n;
  }
  return true;
}

int ReadChunkOverlapped(HANDLE pipe, HANDLE event, HANDLE stop_event, char* buf, DWORD size) {
  ResetEvent(event);
  OVERLAPPED ov = {};
  ov.hEvent = event;
  DWORD n = 0;
  if (!ReadFile(pipe, buf, size, &n, &ov)) {
    DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) return 0;
    HANDLE wait_handles[2] = {event, stop_event};
    DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
    if (w != WAIT_OBJECT_0) {
      CancelIo(pipe);
      DWORD dummy = 0;
      GetOverlappedResult(pipe, &ov, &dummy, TRUE);
      return 0;
    }
    if (!GetOverlappedResult(pipe, &ov, &n, FALSE)) return 0;
  }
  return static_cast<int>(n);
}

}  // namespace

int RunPipeServer(const Options& opts, RepoCache& cache, RequestHandler handler) {
  // Detach from the caller's working directory so a long-lived daemon never pins a folder on disk.
  wchar_t exe_path[MAX_PATH];
  DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  if (exe_len > 0 && exe_len < MAX_PATH) {
    wchar_t* slash = wcsrchr(exe_path, L'\\');
    if (slash) {
      *slash = L'\0';
      SetCurrentDirectoryW(exe_path);
    }
  }

  std::wstring pipe_name = ToWidePipeName(opts.pipe_name);
  if (pipe_name.empty()) {
    LOG(ERROR) << "Invalid pipe name: " << Print(opts.pipe_name);
    return 1;
  }

  HANDLE h = CreatePipeInstance(pipe_name, true);
  if (h == INVALID_HANDLE_VALUE) {
    DWORD err = GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
      LOG(INFO) << "Named pipe " << Print(opts.pipe_name)
                << " is already owned by another instance. Exiting.";
      return 0;
    }
    LOG(ERROR) << "CreateNamedPipeW(" << Print(opts.pipe_name) << ") failed: " << err;
    return 1;
  }

  LOG(INFO) << "Serving requests on named pipe: " << Print(opts.pipe_name);

  HANDLE accept_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  CHECK(accept_event && stop_event) << GetLastError();
  ON_SCOPE_EXIT(&) {
    CloseHandle(accept_event);
    CloseHandle(stop_event);
  };

  std::mutex request_mutex;
  std::atomic<bool> stopping{false};
  std::atomic<int> active_clients{0};
  std::mutex activity_mutex;
  Time last_activity = Clock::now();

  auto TouchActivity = [&] {
    std::lock_guard<std::mutex> lock(activity_mutex);
    last_activity = Clock::now();
  };

  auto RequestStop = [&] {
    stopping.store(true, std::memory_order_relaxed);
    SetEvent(stop_event);
  };

  while (!stopping.load(std::memory_order_relaxed)) {
    if (h == INVALID_HANDLE_VALUE) {
      h = CreatePipeInstance(pipe_name, false);
      if (h == INVALID_HANDLE_VALUE) {
        LOG(ERROR) << "CreateNamedPipeW failed: " << GetLastError();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
    }

    ResetEvent(accept_event);
    OVERLAPPED ov = {};
    ov.hEvent = accept_event;
    bool connected = false;
    if (ConnectNamedPipe(h, &ov)) {
      connected = true;
    } else {
      DWORD err = GetLastError();
      if (err == ERROR_PIPE_CONNECTED) {
        connected = true;
      } else if (err == ERROR_IO_PENDING) {
        HANDLE wait_handles[2] = {accept_event, stop_event};
        while (!stopping.load(std::memory_order_relaxed)) {
          DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, 1000);
          if (w == WAIT_OBJECT_0) {
            DWORD dummy = 0;
            connected = GetOverlappedResult(h, &ov, &dummy, FALSE) != 0;
            break;
          }
          if (w == WAIT_OBJECT_0 + 1) {
            CancelIo(h);
            DWORD dummy = 0;
            GetOverlappedResult(h, &ov, &dummy, TRUE);
            break;
          }
          // Periodic housekeeping on 1-second timeout.
          if (opts.parent_pid >= 0 && !IsProcessAlive(opts.parent_pid)) {
            LOG(INFO) << "Parent process " << opts.parent_pid << " is gone. Exiting.";
            RequestStop();
            CancelIo(h);
            DWORD dummy = 0;
            GetOverlappedResult(h, &ov, &dummy, TRUE);
            break;
          }
          if (opts.repo_ttl >= Duration() && request_mutex.try_lock()) {
            cache.Free(Clock::now() - opts.repo_ttl);
            request_mutex.unlock();
          }
          if (opts.idle_timeout >= Duration() &&
              active_clients.load(std::memory_order_relaxed) == 0) {
            Time idle_since;
            {
              std::lock_guard<std::mutex> lock(activity_mutex);
              idle_since = last_activity;
            }
            if (Clock::now() - idle_since >= opts.idle_timeout) {
              LOG(INFO) << "Idle timeout reached. Exiting.";
              RequestStop();
              CancelIo(h);
              DWORD dummy = 0;
              GetOverlappedResult(h, &ov, &dummy, TRUE);
              break;
            }
          }
        }
      } else {
        LOG(ERROR) << "ConnectNamedPipe failed: " << err;
      }
    }

    if (!connected) {
      CloseHandle(h);
      h = INVALID_HANDLE_VALUE;
      continue;
    }

    TouchActivity();
    HANDLE client_pipe = h;
    // Immediately create the next pipe instance before serving this client so concurrent
    // callers do not hit a window with no listening instance.
    h = CreatePipeInstance(pipe_name, false);

    while (active_clients.load(std::memory_order_relaxed) >= kMaxConcurrentClients &&
           !stopping.load(std::memory_order_relaxed)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    active_clients.fetch_add(1, std::memory_order_relaxed);

    std::thread([&, client_pipe] {
      HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      ON_SCOPE_EXIT(&) {
        if (io_event) CloseHandle(io_event);
        FlushFileBuffers(client_pipe);
        DisconnectNamedPipe(client_pipe);
        CloseHandle(client_pipe);
        active_clients.fetch_sub(1, std::memory_order_relaxed);
      };
      if (!io_event) return;

      std::string buffer;
      char chunk[4096];
      while (!stopping.load(std::memory_order_relaxed)) {
        int n = ReadChunkOverlapped(client_pipe, io_event, stop_event, chunk, sizeof(chunk));
        if (n <= 0) break;
        buffer.append(chunk, n);

        size_t pos = 0;
        bool close_conn = false;
        while (true) {
          size_t eol = buffer.find(kMsgSep, pos);
          if (eol == std::string::npos) break;
          std::string raw(buffer, pos, eol - pos);
          pos = eol + 1;

          std::string reply;
          bool req_shutdown = false;
          try {
            Request req = ParseRequest(raw);
            std::lock_guard<std::mutex> lock(request_mutex);
            handler(std::move(req), reply, req_shutdown);
          } catch (const Exception&) {
            LOG(ERROR) << "Error processing pipe request";
            close_conn = true;
            break;
          }
          TouchActivity();
          if (!reply.empty() && !WriteAllOverlapped(client_pipe, io_event, stop_event, reply)) {
            close_conn = true;
            break;
          }
          if (req_shutdown) {
            FlushFileBuffers(client_pipe);
            RequestStop();
            close_conn = true;
            break;
          }
        }
        if (close_conn) break;
        if (pos > 0) buffer.erase(0, pos);
      }
    }).detach();
  }

  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  // Wait for all client handlers to exit before tearing down stack-owned state.
  while (active_clients.load(std::memory_order_relaxed) > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return 0;
}

}  // namespace gitstatus

#else  // _WIN32

#include "pipe_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "check.h"
#include "logging.h"
#include "print.h"
#include "scope_guard.h"
#include "serialization.h"
#include "time.h"

namespace gitstatus {

namespace {

constexpr int kMaxConcurrentClients = 64;
constexpr int kWriteTimeoutMs = 5000;

// Polls fd for events together with stop_fd. Returns true if fd is ready, false on stop, error or
// timeout.
bool PollWithStop(int fd, short events, int stop_fd, int timeout_ms) {
  pollfd fds[2] = {{fd, events, 0}, {stop_fd, POLLIN, 0}};
  while (true) {
    int n = poll(fds, 2, timeout_ms);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0 || fds[1].revents) return false;
    return fds[0].revents != 0;
  }
}

bool WriteAll(int fd, int stop_fd, const std::string& data) {
  size_t written = 0;
  while (written < data.size()) {
    ssize_t n = send(fd, data.data() + written, data.size() - written, MSG_NOSIGNAL);
    if (n > 0) {
      written += n;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!PollWithStop(fd, POLLOUT, stop_fd, kWriteTimeoutMs)) return false;
    } else {
      return false;
    }
  }
  return true;
}

void SetNonBlocking(int fd) {
  int flags = fcntl(fd, F_GETFL);
  CHECK(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) << Errno();
}

}  // namespace

std::string SocketPath(const std::string& name) {
  if (name.find('/') != std::string::npos) return name;
  const char* runtime = getenv("XDG_RUNTIME_DIR");
  struct stat st;
  if (runtime && *runtime == '/' && stat(runtime, &st) == 0 && S_ISDIR(st.st_mode) &&
      st.st_uid == getuid()) {
    return std::string(runtime) + "/" + name;
  }
  return "/tmp/gitstatusd-" + std::to_string(getuid()) + "/" + name;
}

int RunPipeServer(const Options& opts, RepoCache& cache, RequestHandler handler) {
  std::string path = SocketPath(opts.pipe_name);
  sockaddr_un addr = {};
  if (opts.pipe_name.empty() || path.size() >= sizeof(addr.sun_path)) {
    LOG(ERROR) << "Invalid socket path: " << Print(path);
    return 1;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  // Nobody else may connect to the socket or replace it.
  umask(077);
  std::string dir = path.substr(0, path.rfind('/'));
  if (!dir.empty() && mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    LOG(ERROR) << "mkdir(" << Print(dir) << ") failed: " << Errno();
    return 1;
  }
  struct stat dir_st;
  if (!dir.empty() && (stat(dir.c_str(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode) ||
                       dir_st.st_uid != getuid())) {
    LOG(ERROR) << "Socket directory " << Print(dir) << " is not a directory owned by this user";
    return 1;
  }

  // The lock decides the owner. A socket file without a locked owner is stale.
  std::string lock_path = path + ".lock";
  int lock_fd = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock_fd < 0) {
    LOG(ERROR) << "open(" << Print(lock_path) << ") failed: " << Errno();
    return 1;
  }
  ON_SCOPE_EXIT(&) { close(lock_fd); };
  if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      LOG(INFO) << "Socket " << Print(path) << " is already owned by another instance. Exiting.";
      return 0;
    }
    LOG(ERROR) << "flock(" << Print(lock_path) << ") failed: " << Errno();
    return 1;
  }

  int listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listen_fd < 0) {
    LOG(ERROR) << "socket() failed: " << Errno();
    return 1;
  }
  ON_SCOPE_EXIT(&) { close(listen_fd); };
  unlink(path.c_str());
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(listen_fd, 128) != 0) {
    LOG(ERROR) << "Cannot listen on " << Print(path) << ": " << Errno();
    return 1;
  }
  SetNonBlocking(listen_fd);
  // Remove the socket only while it is still ours: a successor removes a stale one before binding.
  ON_SCOPE_EXIT(&) { unlink(path.c_str()); };

  // A long-lived daemon must not keep the caller's directory busy.
  if (chdir("/") != 0) LOG(WARN) << "chdir(/) failed: " << Errno();
  signal(SIGPIPE, SIG_IGN);

  int stop_pipe[2];
  CHECK(pipe(stop_pipe) == 0) << Errno();
  ON_SCOPE_EXIT(&) {
    close(stop_pipe[0]);
    close(stop_pipe[1]);
  };

  LOG(INFO) << "Serving requests on socket: " << Print(path);

  std::mutex request_mutex;
  std::atomic<bool> stopping{false};
  std::atomic<int> active_clients{0};
  std::mutex activity_mutex;
  Time last_activity = Clock::now();

  auto TouchActivity = [&] {
    std::lock_guard<std::mutex> lock(activity_mutex);
    last_activity = Clock::now();
  };

  auto RequestStop = [&] {
    if (!stopping.exchange(true)) {
      char c = 0;
      while (write(stop_pipe[1], &c, 1) < 0 && errno == EINTR) {}
    }
  };

  while (!stopping.load()) {
    if (!PollWithStop(listen_fd, POLLIN, stop_pipe[0], 1000)) {
      if (stopping.load()) break;
      // Periodic housekeeping, at most once per second while idle.
      if (opts.parent_pid >= 0 && kill(opts.parent_pid, 0) != 0) {
        LOG(INFO) << "Parent process " << opts.parent_pid << " is gone. Exiting.";
        RequestStop();
        break;
      }
      if (opts.repo_ttl >= Duration() && request_mutex.try_lock()) {
        cache.Free(Clock::now() - opts.repo_ttl);
        request_mutex.unlock();
      }
      if (opts.idle_timeout >= Duration() && active_clients.load() == 0) {
        Time idle_since;
        {
          std::lock_guard<std::mutex> lock(activity_mutex);
          idle_since = last_activity;
        }
        if (Clock::now() - idle_since >= opts.idle_timeout) {
          LOG(INFO) << "Idle timeout reached. Exiting.";
          RequestStop();
          break;
        }
      }
      continue;
    }

    int client = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0) {
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
        LOG(ERROR) << "accept4() failed: " << Errno();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      continue;
    }

    TouchActivity();
    while (active_clients.load() >= kMaxConcurrentClients && !stopping.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    active_clients.fetch_add(1);

    std::thread([&, client] {
      ON_SCOPE_EXIT(&) {
        close(client);
        active_clients.fetch_sub(1);
      };
      std::string buffer;
      char chunk[4096];
      while (!stopping.load()) {
        ssize_t n = recv(client, chunk, sizeof(chunk), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          if (!PollWithStop(client, POLLIN, stop_pipe[0], -1)) break;
          continue;
        }
        if (n <= 0) break;
        buffer.append(chunk, n);

        size_t pos = 0;
        bool close_conn = false;
        while (true) {
          size_t eol = buffer.find(kMsgSep, pos);
          if (eol == std::string::npos) break;
          std::string raw(buffer, pos, eol - pos);
          pos = eol + 1;

          std::string reply;
          bool req_shutdown = false;
          try {
            Request req = ParseRequest(raw);
            std::lock_guard<std::mutex> lock(request_mutex);
            handler(std::move(req), reply, req_shutdown);
          } catch (const Exception&) {
            LOG(ERROR) << "Error processing socket request";
            close_conn = true;
            break;
          }
          TouchActivity();
          if (!reply.empty() && !WriteAll(client, stop_pipe[0], reply)) {
            close_conn = true;
            break;
          }
          if (req_shutdown) {
            RequestStop();
            close_conn = true;
            break;
          }
        }
        if (close_conn) break;
        if (pos > 0) buffer.erase(0, pos);
      }
    }).detach();
  }

  // Wait for all client handlers to exit before tearing down stack-owned state.
  while (active_clients.load() > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return 0;
}

}  // namespace gitstatus

#endif  // _WIN32
