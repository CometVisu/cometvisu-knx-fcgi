// Copyright (C) 2026 Christian Mayer and the CometVisu contributors
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

/**
 * @file fcgi_server.cpp
 * @brief FastCGI server implementation — accept loop, request parsing, response writing.
 *
 * The server owns a listen socket (created from FCGI_SOCKET, a Unix path or a
 * TCP port) and uses the FCGX API, so the fork-based worker pool can share the
 * socket: each child calls FCGX_Accept_r() on the inherited fd and the kernel
 * serialises the accepts.  Serving FastCGI from stdin/stdout (the classic
 * spawn-fcgi model) is deliberately not supported: the architecture requires a
 * dedicated cache-reader process that owns the single bus connection, and that
 * process only exists in the socket mode (see AGENTS.md).
 */

#include "fcgi_server.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>

#include "../state/shared_group_cache.h"
#include "../util/debug_log.h"
#include "../util/query_string.h"
#include "client_connection.h"

namespace cvknx {

/// Maximum allowed request body size (64 KB).
/// Prevents OOM from a malicious CONTENT_LENGTH.
inline constexpr int kMaxContentLength = 64 * 1024;

/// How long a connection may take before the worker drops it.
///
/// Covers the two unbounded waits of the FastCGI protocol: a client that never
/// completes its request (slow/silent peer, a half-open connection) and an idle
/// keep-alive connection between two requests.  The long-poll itself is bounded
/// separately (`kMaxClientWaitSec` in read_handler.h) and the client re-creates
/// its request anyway, so 330 s is the natural deadline for the connection too.
inline constexpr int kDefaultConnectionTimeoutMs = 330 * 1000;

/// Slice of the idle wait in the accept loop.
///
/// The listen socket is poll()ed in short slices instead of a blocking
/// accept(), so a shutdown request is noticed within one slice even when no
/// client connects (and no signal interrupts the wait).
inline constexpr int kAcceptPollSliceMs = 250;

namespace {

/// Releases a semaphore token on scope exit.
///
/// The request loop has several exit paths (early `continue`, a throwing
/// handler, an assertion failure in the handler) — all of them must return
/// the token.  A leaked token permanently reduces the capacity of the whole
/// worker pool, because nothing ever restores it.
class SemToken {  // NOLINT(cppcoreguidelines-special-member-functions)
public:
  SemToken() = default;
  explicit SemToken(sem_t* sem) : sem_(sem) {}
  ~SemToken() { release(); }

  SemToken(const SemToken&) = delete;
  SemToken& operator=(const SemToken&) = delete;
  SemToken(SemToken&& other) noexcept : sem_(other.sem_) { other.sem_ = nullptr; }
  SemToken& operator=(SemToken&& other) noexcept {
    if (this != &other) {  // GCOV_EXCL_BR_LINE - self-move-assignment never happens
      release();
      sem_ = other.sem_;
      other.sem_ = nullptr;
    }
    return *this;
  }

  void release() {
    if (sem_ != nullptr) {
      ::sem_post(sem_);
      sem_ = nullptr;
    }
  }

private:
  sem_t* sem_ = nullptr;
};

}  // namespace

namespace {

/// Clears the "serving this connection" marker on every exit path of
/// serve_connection(), so a later shutdown() never touches a stale fd.
class ConnectionGuard {
public:
  explicit ConnectionGuard(std::atomic<int>& active) : active_(active) {}
  ~ConnectionGuard() { active_.store(-1, std::memory_order_relaxed); }
  ConnectionGuard(const ConnectionGuard&) = delete;
  ConnectionGuard& operator=(const ConnectionGuard&) = delete;
  ConnectionGuard(ConnectionGuard&&) = delete;
  ConnectionGuard& operator=(ConnectionGuard&&) = delete;

private:
  std::atomic<int>& active_;
};

/// A `/r` request blocks in a long-poll (and therefore needs a long-poll
/// token) only when `t` is absent or positive.  `t=0` (full read) and `t<0`
/// (cache only) finish immediately and must always be served by the workers
/// reserved for short requests — even when every long-poll slot is occupied.
/// An invalid `t` is handled with an immediate 400 as well.
bool IsLongPollRequest(const FcgiRequest& req) {
  if (req.path() != "/r") {
    return false;
  }
  const QueryString params{req.query_string};
  const auto t = params.get("t");
  if (!t) {
    return true;
  }
  int value = 0;
  const auto [ptr, ec] = std::from_chars(t->data(), t->data() + t->size(), value);
  if (ec != std::errc{} || ptr != t->data() + t->size()) {
    return false;  // invalid t: the handler answers 400 without blocking
  }
  return value > 0;
}

}  // namespace

FcgiServer::FcgiServer() : connection_timeout_ms_(kDefaultConnectionTimeoutMs) {}

FcgiServer::~FcgiServer() {
  shutdown();
}

void FcgiServer::set_handler(RequestHandler handler) {
  handler_ = std::move(handler);
}

void FcgiServer::set_load_shed_semaphore(sem_t* sem) {
  load_shed_sem_ = sem;
}

void FcgiServer::set_concurrency_semaphore(sem_t* sem) {
  concurrency_sem_ = sem;
}

void FcgiServer::set_shared_cache(SharedGroupCache* cache) {
  shared_cache_ = cache;
}

FcgiResponse FcgiServer::invoke_handler(const FcgiRequest& request) {
  try {
    return handler_(request);
  } catch (const std::exception& e) {
    std::cerr << "[ERROR] Request handler threw an exception: " << e.what() << "\n";
  } catch (...) {
    std::cerr << "[ERROR] Request handler threw an unknown exception\n";
  }

  FcgiResponse resp;
  resp.status_code = 500;
  resp.body = R"({"error":"internal error"})";
  return resp;
}

bool FcgiServer::listen(const std::string& socket_path, int backlog) {
  if (socket_path.empty()) {
    return false;
  }
  if (backlog < 1) {
    backlog = 128;
  }
  const int fd = FCGX_OpenSocket(socket_path.c_str(), backlog);
  // GCOV_EXCL_START - this libfcgi terminates the process on a bind failure
  // (exit(2)), so a negative return cannot be provoked from a test.
  if (fd < 0) {
    return false;
  }
  // GCOV_EXCL_STOP
  listen_fd_ = fd;

  // A worker polls the listen fd and only then accepts, so two workers can both
  // see the same connection: the one that loses the race must wait for the next
  // client instead of failing with EAGAIN (which would end its loop).  The
  // blocking mode is also what makes shutdown(listen_fd_) a reliable way to
  // end a blocked accept().
  const int flags = ::fcntl(listen_fd_, F_GETFL, 0);
  if (flags >= 0) {  // GCOV_EXCL_BR_LINE - fcntl() on a fresh fd cannot fail
    (void)::fcntl(listen_fd_, F_SETFL, flags & ~O_NONBLOCK);
  }
  return true;
}

bool FcgiServer::is_listening() const {
  return listen_fd_ >= 0;
}

void FcgiServer::close_listen_socket() {
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
}

int FcgiServer::run() {
  if (!handler_) {
    std::cerr << "[ERROR] No request handler set\n";
    return 1;
  }

  if (listen_fd_ < 0) {
    std::cerr << "[ERROR] No FastCGI listen socket — set FCGI_SOCKET to a Unix socket path or a "
                 "TCP port\n";
    return 1;
  }

  // FCGX_Init() must be called before FCGX_Accept_r() — it sets the
  // libInitialized flag and performs platform-specific setup (OS_LibInit).
  // FCGX_InitRequest() alone does NOT mark the library as initialized.
  //
  // OS_LibInit() also installs libfcgi's own SIGTERM handler (which only
  // reacts while libfcgi itself is blocked in accept()) and ignores
  // SIGINT/SIGQUIT.  This server accepts on its own so that the lifetime of a
  // connection is bounded, which means libfcgi never sees the signal: the
  // worker would swallow SIGTERM and never stop, and would even survive the
  // death of its supervisor (PR_SET_PDEATHSIG).  Keep the disposition the
  // caller (main.cpp / the tests) installed.
  struct sigaction caller_sigterm {};  // SIG_DFL when retrieval fails
  (void)::sigaction(SIGTERM, nullptr, &caller_sigterm);
  // GCOV_EXCL_START - FCGX_Init() only fails on internal resource
  // exhaustion; repeated calls return 0 as well (verified), so no test can
  // reach this branch.
  if (FCGX_Init() != 0) {
    std::cerr << "[ERROR] FCGX_Init failed\n";
    return 1;
  }
  // GCOV_EXCL_STOP
  (void)::sigaction(SIGTERM, &caller_sigterm, nullptr);

  // GCOV_EXCL_START - see above: FCGX_InitRequest() returns 0 for a valid fd
  // and cannot be made to fail from a test.
  // FCGI_FAIL_ACCEPT_ON_INTR makes a signal (SIGTERM, the shutdown self-connect)
  // end a blocked accept() instead of silently restarting it.
  if (FCGX_InitRequest(&request_, listen_fd_, FCGI_FAIL_ACCEPT_ON_INTR) != 0) {
    std::cerr << "[ERROR] FCGX_InitRequest failed\n";
    return 1;
  }
  // GCOV_EXCL_STOP

  // Accept FastCGI connections on our own Unix/TCP socket.  Each worker of
  // the fork-based pool inherits listen_fd_ and accepts independently; the
  // kernel serialises the accept calls.  The accept itself is ours (not
  // libfcgi's) so the connection lifetime is bounded: see serve_connection().
  while (!shutdown_requested_.load(std::memory_order_relaxed)) {
    const int conn = accept_connection();
    if (conn < 0) {
      break;
    }
    serve_connection(conn);
  }

  return 0;
}

void FcgiServer::set_connection_timeout_ms(int timeout_ms) {
  // A non-positive value would make every read time out immediately.
  connection_timeout_ms_ = std::max(1, timeout_ms);
}

int FcgiServer::accept_connection() {
  for (;;) {
    if (shutdown_requested_.load(std::memory_order_relaxed)) {
      return -1;
    }
    struct pollfd pfd {};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, kAcceptPollSliceMs) > 0) {
      // accept() is blocking (see listen()): a wake-up whose connection another
      // worker already accepted simply waits for the next one instead of
      // failing, and shutdown(listen_fd_) ends a blocked accept with EINVAL.
      return ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
    }
  }
}

void FcgiServer::serve_connection(int conn) {
  // The connection lifetime is ours: libfcgi must not close the fd between two
  // requests, and it must not wait for one forever either (the socket timeout
  // below bounds every read and write it performs).
  request_.ipcFd = conn;
  request_.keepConnection = 1;
  active_conn_.store(conn, std::memory_order_relaxed);
  const ConnectionGuard guard(active_conn_);

  for (;;) {
    // Re-applied per iteration: libfcgi may have dropped a stalled connection
    // internally and accepted a fresh one, which has no timeout of its own.
    set_socket_timeout(request_.ipcFd, connection_timeout_ms_);
    if (FCGX_Accept_r(&request_) < 0) {
      // EOF, a stalled request or shutdown.  libfcgi closes the connection on
      // every one of these paths (ipcFd is -1 afterwards).
      return;
    }
    handle_request();
    FCGX_Finish_r(&request_);
    if (request_.ipcFd < 0) {
      return;  // the client did not ask for keep-alive
    }
    // Keep-alive: a client that sends nothing more within the deadline is
    // dropped and the worker returns to accepting new connections.
    if (!wait_for_request(request_.ipcFd, connection_timeout_ms_)) {
      ::close(request_.ipcFd);
      request_.ipcFd = -1;
      return;
    }
  }
}

void FcgiServer::handle_request() {
  // Read the request parameters from the FCGI parameter array.  The
  // spawn-fcgi-era getenv() variant is gone: envp is passed explicitly,
  // which is thread-safe and avoids mutating the global `environ`.
  FcgiRequest req = read_request(request_.envp);
  const int ipc_fd = request_.ipcFd;
  req.is_client_gone = [ipc_fd]() { return is_fcgi_client_gone(ipc_fd); };

  // ---- Capacity limiting for long-poll reads only ----
  // Only /r can hold a worker for hundreds of seconds, so only /r takes a
  // token.  Writes (/w) and logins (/l) finish in microseconds and must
  // never be rejected — a spurious 503 here surfaces in CometVisu as a
  // failed switch operation.
  //
  // The tokens are released by their destructors at the end of this block,
  // i.e. as soon as the handler has returned — *before* the response is
  // written.  Releasing them after FCGX_Finish_r() closed the connection
  // made a sequential client race the previous worker for the capacity: it
  // saw EOF and sent its next /r while that worker still held its token, so
  // a small pool answered a spurious 503.  Every exit path (early `return`,
  // throwing handler) still returns the capacity; a leaked token permanently
  // shrinks the pool.
  FcgiResponse resp;
  {
    SemToken concurrency_token;
    SemToken load_shed_token;
    if (IsLongPollRequest(req)) {
      // R3: a new long-poll of the same session supersedes the old one.
      // Cancel it and wake its waiter before trying to get a slot, then allow
      // a short grace period for that worker to release its token.  The grace
      // period also covers the race where the old worker already finished
      // (client disconnect) but its token has not been returned yet.
      const QueryString params{req.query_string};
      const auto session = params.get("s");
      const bool may_retry = session.has_value();
      if (session && shared_cache_ != nullptr) {
        (void)shared_cache_->supersede_active_polls(*session);
      }
      const auto retry_deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
      int token_failure = 0;  // 0 = ok, 1 = concurrency, 2 = load shedding
      for (;;) {
        if (concurrency_sem_ != nullptr && ::sem_trywait(concurrency_sem_) != 0) {
          if (!may_retry || std::chrono::steady_clock::now() >= retry_deadline) {
            token_failure = 1;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          continue;
        }
        concurrency_token = SemToken(concurrency_sem_);
        if (load_shed_sem_ != nullptr && ::sem_trywait(load_shed_sem_) != 0) {
          concurrency_token.release();
          if (!may_retry || std::chrono::steady_clock::now() >= retry_deadline) {
            token_failure = 2;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          continue;
        }
        load_shed_token = SemToken(load_shed_sem_);
        break;
      }
      if (token_failure == 1) {
        // All workers busy — return 503
        FcgiResponse busy_resp;
        busy_resp.status_code = 503;
        busy_resp.body = R"({"error":"all workers busy"})";
        write_response(busy_resp);
        return;
      }
      if (token_failure == 2) {
        // All workers busy with long-polls — return empty immediately.
        // The client will retry, and this frees up the accept queue for
        // write requests which complete quickly.
        FcgiResponse empty_resp;
        empty_resp.status_code = 503;
        empty_resp.body = R"({"error":"too many long-poll requests"})";
        write_response(empty_resp);
        return;
      }
    }

    DebugLog::http_request(req.request_method, req.request_uri);

    resp = invoke_handler(req);
  }

  DebugLog::http_response(resp.status_code, resp.body);

  write_response(resp);
}

void FcgiServer::set_socket_timeout(int fd, int timeout_ms) {
  struct timeval tv {};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
  // GCOV_EXCL_START - only fails on an invalid fd, which the caller owns
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  // GCOV_EXCL_STOP
}

bool FcgiServer::wait_for_request(int fd, int timeout_ms) {
  struct pollfd pfd {};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  if (rc <= 0) {
    return false;  // timeout, or a signal during the wait (EINTR)
  }
  // POLLIN first: a client that sent a request and then closed its write side
  // still gets that request served.
  return (pfd.revents & POLLIN) != 0;
}

void FcgiServer::shutdown() {
  shutdown_requested_.store(true, std::memory_order_relaxed);

  // A worker that is blocked reading a request (a stalled/slow client) or
  // waiting for the next request on an idle keep-alive connection would
  // otherwise ignore the shutdown for up to FCGI_CONNECTION_TIMEOUT_SEC.
  // shutdown(2) is async-signal-safe, like the rest of this method.
  const int conn = active_conn_.load(std::memory_order_relaxed);
  if (conn >= 0) {
    ::shutdown(conn, SHUT_RDWR);
  }

  if (listen_fd_ >= 0) {
    // Three-step shutdown to reliably unblock workers stuck in accept():
    //
    // Step 1: shutdown(SHUT_RDWR) causes any worker blocked in accept()
    // on this fd to fail with EINVAL.  This is reliable on Linux, unlike
    // close() which may leave accept() blocked indefinitely because the
    // kernel keeps the fd alive while children hold references.
    ::shutdown(listen_fd_, SHUT_RDWR);

    // Step 2: Self-connect to unblock any workers that didn't respond to
    // shutdown().  Each accepted connection gets an immediate EOF (we
    // close our end right away), causing FCGX_Accept_r() to return -1
    // and the worker to exit its loop naturally.
    //
    // Connecting 64 times is a belt-and-suspenders approach — it covers
    // the pathological case where multiple workers were stuck in accept()
    // simultaneously and the kernel delivered the shutdown signal to only
    // one of them.
    // GCOV_EXCL_START - on Linux getsockname() on a listening socket fails
    // with ENOTCONN once shutdown(SHUT_RDWR) ran, so the storm below never
    // executes here; it exists for platforms that keep the socket name.
    struct sockaddr_un addr {};
    socklen_t addr_len = sizeof(addr);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) == 0) {
      const int wakeups = 64;
      for (int i = 0; i < wakeups; ++i) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (fd < 0) {
          break;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const int ret = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), addr_len);
        if (ret == 0 || errno == EINPROGRESS) {
          // Connection queued — one worker will accept it
        } else {
          ::close(fd);
          break;
        }
        ::close(fd);
      }
    }
    // GCOV_EXCL_STOP

    // Step 3: Close the fd.  By now all workers should have exited.
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
}

FcgiRequest FcgiServer::read_request(
    char** envp) {  // NOLINT(readability-convert-member-functions-to-static)
  FcgiRequest req;

  // GCOV_EXCL_START - FCGX_Accept_r() always provides a parameter array.
  if (envp == nullptr) {
    return req;
  }
  // GCOV_EXCL_STOP

  // Helper: find a value by name in a null-terminated envp array.
  // Each entry is "KEY=VALUE". Returns pointer to VALUE part, or nullptr.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  auto get_env = [](char** env_array, const char* name) -> const char* {
    // GCOV_EXCL_START - the caller checks envp and passes literal names.
    if (env_array == nullptr || name == nullptr) {
      return nullptr;
    }
    // GCOV_EXCL_STOP
    const size_t name_len = std::strlen(name);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    for (const char* const* e = const_cast<const char* const*>(env_array); *e != nullptr; ++e) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      if (std::strncmp(*e, name, name_len) == 0 && (*e)[name_len] == '=') {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        return *e + name_len + 1;
      }
    }
    return nullptr;
  };

  auto get_env_or_empty = [&](const char* name) -> const char* {
    const char* val = get_env(envp, name);
    return val != nullptr ? val : "";
  };

  req.request_method = get_env_or_empty("REQUEST_METHOD");
  req.request_uri = get_env_or_empty("REQUEST_URI");
  req.query_string = get_env_or_empty("QUERY_STRING");
  req.content_type = get_env_or_empty("CONTENT_TYPE");
  req.script_name = get_env_or_empty("SCRIPT_NAME");
  req.path_info = get_env_or_empty("PATH_INFO");
  req.server_protocol = get_env_or_empty("SERVER_PROTOCOL");

  // Read request body (for POST data, e.g., filter operations)
  if (req.request_method == "POST" || req.request_method == "PUT") {
    const char* content_length_str = get_env(envp, "CONTENT_LENGTH");
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (content_length_str != nullptr && content_length_str[0] != '\0') {
      int content_length = 0;
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      const char* cl_end = content_length_str + std::strlen(content_length_str);
      auto [ptr, ec] = std::from_chars(content_length_str, cl_end, content_length);
      if (ec != std::errc{} || content_length <= 0) {
        return req;
      }
      if (content_length > kMaxContentLength) {
        std::cerr << "[WARN] CONTENT_LENGTH " << content_length << " exceeds maximum "
                  << kMaxContentLength << ", truncating\n";
        content_length = kMaxContentLength;
      }
      const auto max_len = static_cast<size_t>(content_length);
      req.content.resize(max_len);
      size_t total = 0;
      while (total < max_len) {
        const size_t remaining = max_len - total;
        // FCGX_GetStr() reads from this request's stdin stream (`request_.in`)
        // and returns at most `remaining` bytes, 0 at the end of the body and
        // -1 on error.  The count is clamped so that `total` can never exceed
        // the buffer: an oversized value would make resize() throw out of run()
        // and kill the worker.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const int got = FCGX_GetStr(reinterpret_cast<char*>(req.content.data() + total),
                                    static_cast<int>(remaining), request_.in);
        if (got <= 0) {
          break;  // end of body (or a read error) — keep what arrived
        }
        total += std::min(static_cast<size_t>(got), remaining);
      }
      req.content.resize(total);
    }
  }

  return req;
}

void FcgiServer::write_response(const FcgiResponse& response) {
  // FastCGI has no status line in its protocol: the HTTP status travels as a
  // `Status:` header and Content-Length must be set explicitly, because libfcgi
  // streams the headers and the body through unchanged.
  std::string output;
  output.reserve(256 + response.body.size());

  output += "Status: " + std::to_string(response.status_code) + "\r\n";
  output += "Content-Type: " + response.content_type + "; charset=utf-8\r\n";
  output += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
  output += "\r\n";
  output += response.body;

  FCGX_PutStr(output.data(), static_cast<int>(output.size()), request_.out);
}

}  // namespace cvknx
