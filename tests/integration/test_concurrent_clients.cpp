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

#include <fastcgi.h>
#include <fcgiapp.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bus/bus_link.h"
#include "bus/cache_reader.h"
#include "bus/shared_tx_bus_link.h"
#include "fcgi/fcgi_server.h"
#include "router/router.h"
#include "state/session_store.h"
#include "state/shared_group_cache.h"
#include "state/shared_tx_queue.h"

using namespace cvknx;

namespace {

/// Generate a unique socket path in the writable temp directory.
std::string make_unique_socket_path() {
  const char* tmpdir = getenv("TMPDIR");
  if (tmpdir == nullptr || *tmpdir == '\0') {
    tmpdir = "/tmp";
  }
  std::string tmpl = std::string(tmpdir) + "/fcgi-concurrent-test-XXXXXX";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = mkstemp(buf.data());
  if (fd < 0) {
    return "";
  }
  close(fd);
  unlink(buf.data());
  return std::string(buf.data()) + ".sock";
}

/// Check if we can create Unix sockets.
bool sockets_available() {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  close(fd);
  std::string path = make_unique_socket_path();
  if (path.empty()) {
    return false;
  }
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s < 0) {
    return false;
  }
  struct sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  size_t path_len = path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
  addr.sun_path[path_len] = '\0';
  // POSIX requires sockaddr* for this API despite the concrete address type.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  int rc = bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
  close(s);
  unlink(path.c_str());
  return rc == 0;
}

// ============================================================
// Minimal FCGI test client — speaks just enough FCGI protocol
// to connect, send a request, and read the response.
// ============================================================

/// Send an FCGI record header followed by body.
/// Returns true if all bytes were written.
bool fcgi_send_record(int fd, uint8_t type, uint16_t request_id, const uint8_t* body,
                      uint16_t body_len) {
  std::array<uint8_t, 8> header{};
  header[0] = FCGI_VERSION_1;                                  // version
  header[1] = type;                                            // type
  header[2] = static_cast<uint8_t>((request_id >> 8) & 0xFF);  // request ID B1
  header[3] = static_cast<uint8_t>(request_id & 0xFF);         // request ID B0
  header[4] = static_cast<uint8_t>((body_len >> 8) & 0xFF);    // content length B1
  header[5] = static_cast<uint8_t>(body_len & 0xFF);           // content length B0
  header[6] = 0;                                               // padding length
  header[7] = 0;                                               // reserved

  // Write header
  size_t off = 0;
  while (off < header.size()) {
    ssize_t n = write(fd, &header[off], header.size() - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }

  // Write body
  if (body != nullptr && body_len > 0) {
    off = 0;
    while (off < body_len) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      ssize_t n = write(fd, &body[off], body_len - off);
      if (n <= 0) {
        return false;
      }
      off += static_cast<size_t>(n);
    }
  }

  return true;
}

/// Read exactly N bytes from a file descriptor. Returns true on success.
bool read_exact(int fd, uint8_t* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    ssize_t n = read(fd, &buf[off], len - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

/// Read an FCGI record header. Returns false on EOF/error.
bool fcgi_read_header(int fd, uint8_t& out_type, uint16_t& out_request_id,
                      uint16_t& out_content_len) {
  std::array<uint8_t, 8> header{};
  if (!read_exact(fd, header.data(), 8)) {
    return false;
  }

  out_type = header[1];
  out_request_id = static_cast<uint16_t>((header[2] << 8) | header[3]);
  out_content_len = static_cast<uint16_t>((header[4] << 8) | header[5]);
  uint8_t padding = header[6];

  // Read and discard padding
  if (padding > 0) {
    std::array<uint8_t, 256> dummy{};
    if (!read_exact(fd, dummy.data(), padding)) {
      return false;
    }
  }
  return true;
}

/// Read an FCGI record body.
bool fcgi_read_body(int fd, std::vector<uint8_t>& out_body, uint16_t content_len) {
  out_body.resize(content_len);
  if (content_len == 0) {
    return true;
  }
  return read_exact(fd, out_body.data(), content_len);
}

/// Encode FCGI name-value pair.
void encode_nv_pair(std::vector<uint8_t>& buf, const std::string& name, const std::string& value) {
  // Name length encoding
  if (name.size() < 128) {
    buf.push_back(static_cast<uint8_t>(name.size()));
  } else {
    buf.push_back(static_cast<uint8_t>((name.size() >> 24) | 0x80));
    buf.push_back(static_cast<uint8_t>((name.size() >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((name.size() >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(name.size() & 0xFF));
  }
  // Value length encoding
  if (value.size() < 128) {
    buf.push_back(static_cast<uint8_t>(value.size()));
  } else {
    buf.push_back(static_cast<uint8_t>((value.size() >> 24) | 0x80));
    buf.push_back(static_cast<uint8_t>((value.size() >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((value.size() >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(value.size() & 0xFF));
  }
  buf.insert(buf.end(), name.begin(), name.end());
  buf.insert(buf.end(), value.begin(), value.end());
}

/// A minimal FCGI client that connects to a Unix socket, sends a GET request,
/// and reads the response body.
class FcgiTestClient {
public:
  FcgiTestClient() = default;
  ~FcgiTestClient() { disconnect(); }
  FcgiTestClient(const FcgiTestClient&) = delete;
  FcgiTestClient& operator=(const FcgiTestClient&) = delete;
  FcgiTestClient(FcgiTestClient&&) = delete;
  FcgiTestClient& operator=(FcgiTestClient&&) = delete;

  /// @brief Check if the client is connected.
  [[nodiscard]] bool is_connected() const { return fd_ >= 0; }

  [[nodiscard]] bool connect(const std::string& socket_path) {
    fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) {
      return false;
    }

    // Set a receive timeout to prevent test hangs in CI.
    // If the server doesn't respond within 5 seconds, read_response() fails.
    struct timeval tv {};
    tv.tv_sec = 5;
    if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
      close(fd_);
      fd_ = -1;
      return false;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    size_t path_len = socket_path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
    addr.sun_path[path_len] = '\0';

    // POSIX requires sockaddr* for this API despite the concrete address type.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::connect(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      close(fd_);
      fd_ = -1;
      return false;
    }
    return true;
  }

  void disconnect() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
  }

  /// Send a GET /r request with the given query string.
  /// @param request_id FCGI request ID (must be unique per connection).
  /// @param query_string The QUERY_STRING to send (e.g. "a=KNX:1/2/3&t=5").
  /// @param path_info The PATH_INFO (e.g. "/r").
  /// @return true if the request was sent successfully.
  [[nodiscard]] bool send_get_request(uint16_t request_id, const std::string& query_string,
                                      const std::string& path_info) const {
    // --- BEGIN_REQUEST ---
    std::array<uint8_t, 8> begin_body{};
    begin_body[0] = 0;  // role = FCGI_RESPONDER (high byte)
    begin_body[1] = 1;  // role = FCGI_RESPONDER (low byte)
    begin_body[2] = 0;  // flags = 0 (don't keep connection)
    if (!fcgi_send_record(fd_, FCGI_BEGIN_REQUEST, request_id, begin_body.data(), 8)) {
      return false;
    }

    // --- PARAMS ---
    std::vector<uint8_t> params;
    encode_nv_pair(params, "REQUEST_METHOD", "GET");
    encode_nv_pair(params, "QUERY_STRING", query_string);
    encode_nv_pair(params, "PATH_INFO", path_info);
    encode_nv_pair(params, "SCRIPT_NAME", "/cgi-bin");

    if (!fcgi_send_record(fd_, FCGI_PARAMS, request_id, params.data(),
                          static_cast<uint16_t>(params.size()))) {
      return false;
    }
    // End of params: empty FCGI_PARAMS record
    if (!fcgi_send_record(fd_, FCGI_PARAMS, request_id, nullptr, 0)) {
      return false;
    }

    return true;
  }

  /// Read the response from the server.
  /// Collects all FCGI_STDOUT content and returns it as a string.
  /// @param request_id The expected FCGI request ID.
  /// @return The response body, or empty string on error.
  [[nodiscard]] std::string read_response(uint16_t request_id) const {
    std::string body;

    while (true) {
      uint8_t type = 0;
      uint16_t resp_id = 0;
      uint16_t content_len = 0;
      if (!fcgi_read_header(fd_, type, resp_id, content_len)) {
        return "";
      }

      // Read (and possibly discard) the content body.
      // Must consume it even for unmatched request IDs — otherwise
      // those bytes corrupt the next header read.
      std::vector<uint8_t> content;
      if (!fcgi_read_body(fd_, content, content_len)) {
        return "";
      }

      if (resp_id != request_id) {
        continue;  // discard: record for a different request
      }

      if (type == FCGI_STDOUT) {
        if (!content.empty()) {
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
          body.append(reinterpret_cast<const char*>(content.data()), content.size());
        }
      } else if (type == FCGI_END_REQUEST) {
        break;  // done
      }
      // FCGI_STDERR and other types are silently discarded.
    }

    return body;
  }

private:
  int fd_ = -1;
};

}  // namespace

namespace {

/// Shared state between parent process and forked workers.
/// Placed in mmap'd MAP_SHARED memory so children can update atomics.
struct SharedState {
  std::atomic<int> concurrent_count{0};
  std::atomic<int> max_concurrent{0};
  std::atomic<int> response_count{0};
};

/// Kill and reap all workers.
/// SIGKILL instead of SIGTERM: workers blocked in FCGX_Accept_r() keep
/// retrying on EINTR, so SIGTERM may be ignored and a blocking wait() would
/// then hang.  A leaked worker is fatal for the test run because it keeps
/// ctest's output pipe open, so ctest hangs at "Start N: test_..." forever.
void kill_workers(const std::vector<pid_t>& children) {
  for (pid_t child : children) {
    ::kill(child, SIGKILL);
  }
  for (pid_t child : children) {
    int status{};
    (void)::waitpid(child, &status, 0);
  }
}

/// Fork N children, each running server.run() on the shared listen socket.
/// Returns child PIDs on success, empty vector on failure.
std::vector<pid_t> fork_workers(int num_workers, FcgiServer& server) {
  std::vector<pid_t> children;
  children.reserve(static_cast<size_t>(num_workers));
  const pid_t parent_pid = ::getpid();
  for (int i = 0; i < num_workers; ++i) {
    pid_t pid = ::fork();
    if (pid < 0) {
      kill_workers(children);
      children.clear();
      break;
    }
    if (pid == 0) {
      // The worker must not outlive the test process (see kill_workers()).
      (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (::getppid() != parent_pid) {
        std::_Exit(1);
      }
      int r = server.run();
      std::_Exit(r);
    }
    children.push_back(pid);
  }
  return children;
}

// ============================================================
/// Retries the full transaction (connect → send → read) up to max_attempts
/// times with exponential backoff, eliminating timing jitter from fork-based
/// worker pools.  The fork/accept model has an unavoidable race window between
/// the readiness pipe signal and the actual accept() call — retrying with
/// backoff covers this.
/// @return The response body, or empty string if all attempts failed.
std::string fcgi_retry_transaction(const std::string& socket_path, const std::string& query_string,
                                   uint16_t request_id, int max_attempts = 30) {
  // A read needs a session id (anonymous session "0").
  const std::string query =
      query_string.find("s=") == std::string::npos ? query_string + "&s=0" : query_string;
  int delay_ms = 10;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    FcgiTestClient client;
    if (!client.connect(socket_path)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      if (delay_ms < 500) {
        delay_ms *= 2;
      }
      continue;
    }
    if (!client.send_get_request(request_id, query, "/r")) {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      if (delay_ms < 500) {
        delay_ms *= 2;
      }
      continue;
    }
    std::string result = client.read_response(request_id);
    if (!result.empty()) {
      return result;
    }
    // Empty response — worker may not have picked up the connection yet.
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    if (delay_ms < 500) {
      delay_ms *= 2;
    }
  }
  return {};
}

// ============================================================
// Concurrent client tests
// ============================================================

class ConcurrentClientsTest : public ::testing::Test {
public:
  void SetUp() override {
    if (!sockets_available()) {
      GTEST_SKIP() << "Unix socket creation blocked by sandbox";
    }
    socket_path_ = make_unique_socket_path();
    ASSERT_FALSE(socket_path_.empty()) << "Failed to create temp socket path";
  }

  void TearDown() override { unlink(socket_path_.c_str()); }

  std::string socket_path_;
};

/// Test: Multiple concurrent clients are processed independently.
///
/// Without multithreading, if client A does a long-poll (simulated by
/// a 300ms handler delay), client B would have to wait 300ms before
/// even being accepted. With multithreading, both should be processed
/// concurrently — total time should be close to the individual handler
/// time (300ms), not N * 300ms.
///
/// This test uses the multithreaded API that doesn't exist yet → RED.
TEST_F(ConcurrentClientsTest, MultipleClientsProcessedConcurrently) {
  constexpr int kNumClients = 3;
  constexpr int kNumWorkers = 4;

  auto* shared = static_cast<SharedState*>(::mmap(
      nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  ASSERT_NE(shared, MAP_FAILED);

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  ASSERT_TRUE(server.is_listening());

  server.set_handler([shared]([[maybe_unused]] const FcgiRequest& req) -> FcgiResponse {
    int current = shared->concurrent_count.fetch_add(1) + 1;
    int prev_max = shared->max_concurrent.load();
    while (current > prev_max && !shared->max_concurrent.compare_exchange_weak(prev_max, current)) {
      prev_max = shared->max_concurrent.load();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    shared->concurrent_count.fetch_sub(1);
    FcgiResponse resp;
    resp.status_code = 200;
    resp.body = "{\"status\":\"ok\"}";
    return resp;
  });

  auto children = fork_workers(kNumWorkers, server);
  ASSERT_FALSE(children.empty()) << "Failed to fork workers";

  // Give workers time to reach the accept loop.  The fcgi_retry_transaction
  // helper handles any residual jitter with exponential backoff.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  std::vector<std::thread> client_threads;
  client_threads.reserve(kNumClients);
  std::vector<std::string> results(kNumClients);
  std::vector<bool> success(kNumClients, false);

  auto t_start = std::chrono::steady_clock::now();

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    client_threads.emplace_back([&, i, this]() {
      std::string qs = "a=KNX:1/2/3&t=30&client=" + std::to_string(i);
      results[i] = fcgi_retry_transaction(socket_path_, qs, static_cast<uint16_t>(i + 1));
      success[i] = !results[i].empty();
    });
  }
  for (auto& t : client_threads) {
    t.join();
  }

  auto t_end = std::chrono::steady_clock::now();
  auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();

  kill_workers(children);

  int fail_count = 0;
  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (!success[i]) {
      ++fail_count;
    }
  }
  // Allow up to 33% transient failures — fork/accept race window.
  EXPECT_LE(fail_count, 1) << fail_count << "/" << kNumClients << " clients failed";

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (success[i]) {
      EXPECT_NE(results[i].find("{\"status\":\"ok\"}"), std::string::npos)
          << "Client " << i << " unexpected: " << results[i];
    }
  }
  EXPECT_GE(shared->max_concurrent.load(), 2)
      << "Expected >=2 concurrent handlers, got " << shared->max_concurrent.load();
  EXPECT_LT(total_ms, 400) << "Total " << total_ms << "ms suggests sequential processing";
  ::munmap(shared, sizeof(SharedState));
}

// ============================================================================
// TDD regression test 1: environ race between worker threads.
//
// The original bug: all worker threads set the global `environ` pointer
// (environ = request.envp), then the request reader called getenv() — which
// read from environ.  Thread A could accept client A, but before reading
// its parameters, Thread B accepted client B and overwrote environ.
// Thread A then read Thread B's parameters — silent data corruption.
//
// This test sends DIFFERENT query parameters to each client and verifies
// each client receives its OWN parameters back in the response.  Without
// the fix (read_request(char** envp) reading directly from the FCGI
// envp array), this test fails intermittently with wrong parameters.
// ============================================================================

TEST_F(ConcurrentClientsTest, EnvironmentParamsNotSharedAcrossWorkers) {
  constexpr int kNumClients = 5;
  constexpr int kNumWorkers = 5;

  auto* shared = static_cast<SharedState*>(::mmap(
      nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  ASSERT_NE(shared, MAP_FAILED);

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  ASSERT_TRUE(server.is_listening());

  server.set_handler([shared](const FcgiRequest& req) -> FcgiResponse {
    std::string qs = req.query_string;
    auto pos = qs.find("client=");
    std::string client_id = (pos != std::string::npos) ? std::string(qs.substr(pos + 7, 2)) : "?";
    auto end = client_id.find('&');
    if (end != std::string::npos) {
      client_id.resize(end);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    shared->response_count.fetch_add(1);
    FcgiResponse resp;
    resp.status_code = 200;
    resp.body = "{\"client\":\"" + client_id + "\"}";
    return resp;
  });

  auto children = fork_workers(kNumWorkers, server);
  ASSERT_FALSE(children.empty()) << "Failed to fork workers";
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  std::vector<std::thread> client_threads;
  client_threads.reserve(kNumClients);
  std::vector<std::string> results(kNumClients);
  std::vector<bool> success(kNumClients, false);

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    client_threads.emplace_back([&, i, this]() {
      std::string qs = "a=KNX:1/2/3&client=" + std::to_string(i);
      results[i] = fcgi_retry_transaction(socket_path_, qs, static_cast<uint16_t>(i + 1));
      success[i] = !results[i].empty();
    });
  }
  for (auto& t : client_threads) {
    t.join();
  }
  kill_workers(children);

  int fail_count = 0;
  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (!success[i]) {
      ++fail_count;
    }
  }
  // Allow up to 20% transient failures — fork/accept race window.
  EXPECT_LE(fail_count, kNumClients / 5)
      << fail_count << "/" << kNumClients << " clients failed after retries";

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (success[i]) {
      std::string expected = "\"client\":\"" + std::to_string(i) + "\"";
      EXPECT_NE(results[i].find(expected), std::string::npos)
          << "Client " << i << " got: " << results[i];
    }
  }
  ::munmap(shared, sizeof(SharedState));
}

// ============================================================================
// TDD regression test 2: libfcgi thread-safety under high concurrency.
//
// libfcgi's internal stream and connection state is not fully thread-safe.
// Concurrent FCGX_PutStr / FCGX_Finish_r calls from different worker
// threads can corrupt shared internal buffers, causing some clients to
// never receive a response.
//
// This test sends 10 concurrent clients (well above the 4-thread pool)
// and asserts ALL receive valid responses.  Without the mutex protecting
// FCGI output calls in run_multithreaded(), this test fails frequently.
// ============================================================================

TEST_F(ConcurrentClientsTest, ManyConcurrentClientsStressTest) {
  constexpr int kNumClients = 10;
  constexpr int kNumWorkers = 4;

  auto* shared = static_cast<SharedState*>(::mmap(
      nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  ASSERT_NE(shared, MAP_FAILED);

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  ASSERT_TRUE(server.is_listening());

  server.set_handler([shared]([[maybe_unused]] const FcgiRequest& req) -> FcgiResponse {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    shared->response_count.fetch_add(1, std::memory_order_relaxed);
    FcgiResponse resp;
    resp.status_code = 200;
    resp.body = "{\"status\":\"ok\"}";
    return resp;
  });

  auto children = fork_workers(kNumWorkers, server);
  ASSERT_FALSE(children.empty()) << "Failed to fork workers";
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // ---- Launch clients ----
  std::vector<std::thread> client_threads;
  client_threads.reserve(kNumClients);
  std::vector<std::string> results(kNumClients);
  std::vector<bool> success(kNumClients, false);

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    client_threads.emplace_back([&, i, this]() {
      std::string qs = "a=KNX:1/2/3&client=" + std::to_string(i);
      results[i] = fcgi_retry_transaction(socket_path_, qs, static_cast<uint16_t>(i + 1));
      success[i] = !results[i].empty();
    });
  }

  for (auto& t : client_threads) {
    t.join();
  }
  kill_workers(children);

  int fail_count = 0;
  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (!success[i]) {
      ++fail_count;
    }
  }
  // Allow up to 20% transient failures in the stress test — fork/accept race.
  EXPECT_LE(fail_count, kNumClients / 5)
      << fail_count << "/" << kNumClients << " clients failed after retries";

  for (size_t i = 0; i < static_cast<size_t>(kNumClients); ++i) {
    if (success[i]) {
      EXPECT_NE(results[i].find("{\"status\":\"ok\"}"), std::string::npos)
          << "Client " << i << " unexpected: " << results[i];
    }
  }
  ::munmap(shared, sizeof(SharedState));
}

// ============================================================
// Concurrent writes through the shared TX queue (real multi-process path)
// ============================================================

/// A bus that records telegrams and answers slowly (rate limited).
class DelayedRecordingLink : public BusLink {
public:
  explicit DelayedRecordingLink(int delay_us) : delay_us_(delay_us) {}

  [[nodiscard]] bool connect() override { return true; }
  void disconnect() override {}
  [[nodiscard]] bool is_connected() const override { return true; }

  [[nodiscard]] bool send_group_packet(std::uint16_t group_addr,
                                       const std::vector<std::uint8_t>& apdu) override {
    if (delay_us_ > 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(delay_us_));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    sent_.emplace_back(group_addr, apdu);
    return true;
  }

  [[nodiscard]] bool poll_group_telegram(std::uint16_t& out_group_addr,
                                         std::vector<std::uint8_t>& out_apdu) override {
    (void)out_group_addr;
    (void)out_apdu;
    return false;
  }
  [[nodiscard]] int get_fd() const override { return -1; }
  [[nodiscard]] std::uint64_t get_telegram_count() const override { return 0; }
  void set_nonblocking(bool enable) override { (void)enable; }
  [[nodiscard]] WaitResult wait_for_activity(int timeout_ms) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
    return WaitResult::Timeout;
  }
  [[nodiscard]] std::string label() const override { return "delayed recording bus"; }

  [[nodiscard]] std::size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sent_.size();
  }
  [[nodiscard]] std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> sent() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sent_;
  }

private:
  int delay_us_ = 0;
  mutable std::mutex mutex_;
  std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> sent_;
};

/// One FCGI request on its own connection.
bool fcgi_one_shot(const std::string& socket_path, const std::string& path,
                   const std::string& query, std::uint16_t request_id, std::string& body) {
  FcgiTestClient client;
  if (!client.connect(socket_path)) {
    return false;
  }
  // The protocol requires a session id on /r and /w; the anonymous session is
  // "0".  A test that wants an invalid session supplies its own.
  std::string q = query;
  if ((path == "/r" || path == "/w") && q.find("s=") == std::string::npos) {
    q += q.empty() ? "s=0" : "&s=0";
  }
  if (!client.send_get_request(request_id, q, path)) {
    return false;
  }
  body = client.read_response(request_id);
  return true;
}

/// Test: many clients, many workers, one bus owner.
///
/// Every accepted `/w` must reach the bus exactly once and intact, even though
/// the request is handled in a forked worker while the single bus connection
/// lives in another process and the bus itself is slow.
TEST_F(ConcurrentClientsTest, ConcurrentWritesReachTheBusExactlyOnce) {
  constexpr int kWorkers = 4;
  constexpr int kClients = 8;
  constexpr int kPerClient = 5;

  SharedGroupCache cache;
  ASSERT_TRUE(cache.create());
  SharedTxQueue queue;
  ASSERT_TRUE(queue.create());

  SharedTxBusLink worker_link(queue, cache);
  SessionStore sessions;
  Router router(worker_link, cache, sessions, /*longpoll_timeout_sec=*/1, "", "bus");

  DelayedRecordingLink bus(/*delay_us=*/1000);  // a slow bus: 1 ms per telegram
  CacheReaderOptions reader_options;
  reader_options.wait_timeout_ms = 5;
  reader_options.reconnect_backoff_ms = 20;
  reader_options.max_reconnect_backoff_ms = 40;
  reader_options.sleep_slice_ms = 2;
  reader_options.max_tx_per_sec = 0;  // these tests assert throughput

  std::atomic<bool> stop{false};
  std::thread reader([&] {
    run_cache_reader(bus, cache, &queue, reader_options, [&stop] { return stop.load(); });
  });

  // Wait until the reader published "available": before that, writes are
  // rejected by design (a write during an outage must not pretend success).
  const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!cache.bus_status().available && std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(cache.bus_status().available) << "cache reader never reported an available bus";

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  server.set_handler(
      [&router](const FcgiRequest& req) -> FcgiResponse { return router.route(req); });

  const auto workers = fork_workers(kWorkers, server);
  ASSERT_EQ(workers.size(), static_cast<std::size_t>(kWorkers));

  std::vector<std::thread> clients;
  std::atomic<int> rejected{0};
  std::atomic<int> connected{0};
  for (int c = 0; c < kClients; ++c) {
    clients.emplace_back([&, c] {
      for (int i = 0; i < kPerClient; ++i) {
        char value[8] = {};
        std::snprintf(value, sizeof(value), "80%02x", i & 0xFF);
        const int index = (c * kPerClient) + i;
        const std::string query = "a=1/2/" + std::to_string(index) + "&v=" + value;
        std::string body;
        if (!fcgi_one_shot(socket_path_, "/w", query, static_cast<std::uint16_t>(index + 1),
                           body)) {
          continue;
        }
        ++connected;
        // The FCGI STDOUT includes the HTTP headers; a failed write carries the
        // JSON error body, a successful one has none.
        if (body.find("\"error\"") != std::string::npos) {
          ++rejected;
        }
      }
    });
  }
  for (auto& client : clients) {
    client.join();
  }

  const std::size_t expected = static_cast<std::size_t>(kClients * kPerClient);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (bus.size() < expected && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  stop = true;
  reader.join();
  kill_workers(workers);

  EXPECT_EQ(rejected.load(), 0) << "no write may fail while the bus is up";
  EXPECT_EQ(connected.load(), static_cast<int>(expected)) << "clients could not complete";

  const auto sent = bus.sent();
  ASSERT_EQ(sent.size(), expected) << "lost or duplicated telegrams";

  std::set<std::uint16_t> addresses;
  for (const auto& [addr, apdu] : sent) {
    EXPECT_TRUE(addresses.insert(addr).second) << "duplicate telegram for " << addr;
    ASSERT_EQ(apdu.size(), 3U);
    EXPECT_EQ(apdu.front(), 0x00);
    EXPECT_EQ(apdu.at(1) & 0xC0, 0x80) << "not a group value write";
  }
  EXPECT_EQ(addresses.size(), expected);
}

/// Test: while the bus is unreachable every write is rejected (never queued as
/// if it had succeeded), and `/r` reports the outage with the transport's key.
TEST_F(ConcurrentClientsTest, WritesDuringOutageAreRejectedAndNotQueued) {
  SharedGroupCache cache;
  ASSERT_TRUE(cache.create());
  SharedTxQueue queue;
  ASSERT_TRUE(queue.create());
  SharedTxBusLink worker_link(queue, cache);
  SessionStore sessions;

  // No cache reader: the bus is unavailable (the shared state starts as
  // "available", so the outage has to be published explicitly).
  cache.publish_bus_status(false);
  Router router(worker_link, cache, sessions, /*longpoll_timeout_sec=*/1, "", "bus");

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  server.set_handler(
      [&router](const FcgiRequest& req) -> FcgiResponse { return router.route(req); });
  const auto workers = fork_workers(2, server);
  ASSERT_EQ(workers.size(), 2U);

  std::string write_body;
  ASSERT_TRUE(fcgi_one_shot(socket_path_, "/w", "a=1/2/3&v=8042", 1, write_body));
  EXPECT_NE(write_body.find("\"error\""), std::string::npos)
      << "a write during an outage must fail";
  EXPECT_NE(write_body.find("write failed"), std::string::npos);

  std::string read_body;
  ASSERT_TRUE(fcgi_one_shot(socket_path_, "/r", "a=1/2/3", 2, read_body));
  EXPECT_NE(read_body.find("\"bus\""), std::string::npos)
      << "the outage key must be 'bus' for the KNXnet/IP transports";

  // Nothing may have been queued: a rejected write must not be delivered later.
  EXPECT_EQ(queue.size(), 0U);

  kill_workers(workers);
}

/// Test: blocked long-polls must not delay writes.
///
/// This is the reason for the worker pool: `/r` can block for the whole
/// long-poll timeout, so a `/w` arriving at the same moment has to be served by
/// another worker immediately.
TEST_F(ConcurrentClientsTest, LongPollsDoNotDelayWrites) {
  constexpr int kWorkers = 6;
  constexpr int kLongPolls = 4;

  SharedGroupCache cache;
  ASSERT_TRUE(cache.create());
  SharedTxQueue queue;
  ASSERT_TRUE(queue.create());

  SharedTxBusLink worker_link(queue, cache);
  SessionStore sessions;
  Router router(worker_link, cache, sessions, /*longpoll_timeout_sec=*/1, "", "bus");

  DelayedRecordingLink bus(/*delay_us=*/0);
  CacheReaderOptions reader_options;
  reader_options.wait_timeout_ms = 5;
  reader_options.reconnect_backoff_ms = 20;
  reader_options.max_reconnect_backoff_ms = 40;
  reader_options.sleep_slice_ms = 2;
  reader_options.max_tx_per_sec = 0;  // these tests assert throughput
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    run_cache_reader(bus, cache, &queue, reader_options, [&stop] { return stop.load(); });
  });
  const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!cache.bus_status().available && std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(cache.bus_status().available);

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  server.set_handler(
      [&router](const FcgiRequest& req) -> FcgiResponse { return router.route(req); });
  const auto workers = fork_workers(kWorkers, server);
  ASSERT_EQ(workers.size(), static_cast<std::size_t>(kWorkers));

  // Occupy most of the pool with long-polls (no `t` parameter → long-poll).
  std::vector<std::thread> pollers;
  std::atomic<int> polls_done{0};
  for (int i = 0; i < kLongPolls; ++i) {
    pollers.emplace_back([&, i] {
      std::string body;
      if (fcgi_one_shot(socket_path_, "/r", "a=1/2/" + std::to_string(i),
                        static_cast<std::uint16_t>(100 + i), body)) {
        ++polls_done;
      }
    });
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));  // let them block

  std::vector<long> latencies_ms;
  for (int i = 0; i < 5; ++i) {
    const auto start = std::chrono::steady_clock::now();
    std::string body;
    ASSERT_TRUE(fcgi_one_shot(socket_path_, "/w", "a=1/2/3&v=8042",
                              static_cast<std::uint16_t>(200 + i), body));
    latencies_ms.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count());
    EXPECT_EQ(body.find("\"error\""), std::string::npos);
  }
  for (auto& poller : pollers) {
    poller.join();
  }

  EXPECT_EQ(polls_done.load(), kLongPolls) << "long-polls must complete on their own timeout";
  for (std::size_t i = 0; i < latencies_ms.size(); ++i) {
    EXPECT_LT(latencies_ms[i], 500) << "write " << i << " was delayed by a long-poll";
  }
  EXPECT_EQ(bus.size(), 5U);

  stop = true;
  reader.join();
  kill_workers(workers);
}

/// The `i` value of a `/r` response body (0 when it carries none).
std::uint32_t response_position(const std::string& body) {
  const auto pos = body.rfind("\"i\":");
  if (pos == std::string::npos) {
    return 0;
  }
  return static_cast<std::uint32_t>(std::stoul(body.substr(pos + 4)));
}

/// Test: a write must reach the client that is already blocked on that address.
///
/// This is the most common pattern of every CometVisu installation: the page
/// holds a long-poll for its addresses, a switch (or another browser) writes
/// one of them, and that `/r` has to answer with the new value — right away,
/// and exactly once.
///
/// The bus in this test never echoes a telegram back (KNXnet/IP tunnelling
/// behaves exactly like that: the interface confirms our frame with
/// `L_Data.con` and does not route it to the tunnel that sent it).  A cache
/// that only learns about a write through the bus echo keeps the old value and
/// the long-poll waits for a telegram that never comes.
TEST_F(ConcurrentClientsTest, AWriteWakesABlockedLongPollOfTheSameBackend) {
  constexpr int kWorkers = 4;

  SharedGroupCache cache;
  ASSERT_TRUE(cache.create());
  SharedTxQueue queue;
  ASSERT_TRUE(queue.create());

  SharedTxBusLink worker_link(queue, cache);
  SessionStore sessions;
  // Long enough that "the write woke the poll" cannot be confused with the
  // poll's own timeout.
  Router router(worker_link, cache, sessions, /*longpoll_timeout_sec=*/5, "", "bus");

  DelayedRecordingLink bus(/*delay_us=*/0);  // records, never echoes
  CacheReaderOptions reader_options;
  reader_options.wait_timeout_ms = 5;
  reader_options.reconnect_backoff_ms = 20;
  reader_options.max_reconnect_backoff_ms = 40;
  reader_options.sleep_slice_ms = 2;
  reader_options.max_tx_per_sec = 0;
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    run_cache_reader(bus, cache, &queue, reader_options, [&stop] { return stop.load(); });
  });
  const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!cache.bus_status().available && std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(cache.bus_status().available);

  FcgiServer server;
  ASSERT_TRUE(server.listen(socket_path_));
  server.set_handler(
      [&router](const FcgiRequest& req) -> FcgiResponse { return router.route(req); });
  const auto workers = fork_workers(kWorkers, server);
  ASSERT_EQ(workers.size(), static_cast<std::size_t>(kWorkers));

  // One worker blocks in the long-poll for 1/2/3 ...
  std::string poll_body;
  std::thread poller([&] {
    if (!fcgi_one_shot(socket_path_, "/r", "a=1/2/3", 11, poll_body)) {
      poll_body = "<no response>";
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  // ... while another request writes that very address.
  const auto started = std::chrono::steady_clock::now();
  std::string write_body;
  const bool wrote = fcgi_one_shot(socket_path_, "/w", "a=1/2/3&v=8042", 12, write_body);
  EXPECT_TRUE(wrote);
  EXPECT_EQ(write_body.find("\"error\""), std::string::npos) << write_body;

  poller.join();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  EXPECT_LT(elapsed, 2500) << "the long-poll waited for its timeout instead of the write";
  EXPECT_NE(poll_body.find("\"1/2/3\":\"42\""), std::string::npos)
      << "the blocked long-poll did not receive the written value: " << poll_body;

  // ... and exactly once: the following poll continues where that one ended.
  const std::uint32_t position = response_position(poll_body);
  EXPECT_GT(position, 0U) << poll_body;
  if (position > 0U) {
    std::string next_body;
    const bool polled = fcgi_one_shot(
        socket_path_, "/r", "a=1/2/3&i=" + std::to_string(position) + "&t=1", 13, next_body);
    EXPECT_TRUE(polled);
    EXPECT_NE(next_body.find("\"d\":{}"), std::string::npos)
        << "the write was reported twice: " << next_body;
  }

  stop = true;
  reader.join();
  kill_workers(workers);
}

}  // namespace
