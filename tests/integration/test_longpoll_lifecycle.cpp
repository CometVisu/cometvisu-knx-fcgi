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
 * @file test_longpoll_lifecycle.cpp
 * @brief End-to-end worker lifecycle tests for issue #1594 (U1-U3, I1-I3).
 *
 * Runs the real FcgiServer with a forked worker pool, the real Router and
 * ReadHandler, the shared cache and the shared session store.  The semaphore
 * value is the internal long-poll worker counter: it starts at the configured
 * capacity and must return to it after a client abort or a session supersede.
 */

#include <fastcgi.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "fcgi/fcgi_server.h"
#include "mock_bus_link.h"
#include "router/router.h"
#include "state/session_store.h"
#include "state/shared_group_cache.h"

using namespace cvknx;

namespace {

std::string make_unique_socket_path() {
  const char* tmpdir = getenv("TMPDIR");
  if (tmpdir == nullptr || *tmpdir == '\0') {
    tmpdir = "/tmp";
  }
  std::string tmpl = std::string(tmpdir) + "/fcgi-longpoll-XXXXXX";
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
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  int rc = bind(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
  close(s);
  unlink(path.c_str());
  return rc == 0;
}

// ---- Minimal FastCGI client ----

bool write_all_fd(int fd, const uint8_t* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const ssize_t n = ::write(fd, data + off, len - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool send_record(int fd, uint8_t type, uint16_t request_id, const uint8_t* body, uint16_t len) {
  std::array<uint8_t, 8> header{};
  header[0] = FCGI_VERSION_1;
  header[1] = type;
  header[2] = static_cast<uint8_t>((request_id >> 8) & 0xFF);
  header[3] = static_cast<uint8_t>(request_id & 0xFF);
  header[4] = static_cast<uint8_t>((len >> 8) & 0xFF);
  header[5] = static_cast<uint8_t>(len & 0xFF);
  if (!write_all_fd(fd, header.data(), header.size())) {
    return false;
  }
  return body == nullptr || len == 0 || write_all_fd(fd, body, len);
}

void encode_nv(std::vector<uint8_t>& buf, const std::string& name, const std::string& value) {
  auto put_len = [&buf](size_t n) {
    if (n < 128) {
      buf.push_back(static_cast<uint8_t>(n));
    } else {
      buf.push_back(static_cast<uint8_t>((n >> 24) | 0x80));
      buf.push_back(static_cast<uint8_t>((n >> 16) & 0xFF));
      buf.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
      buf.push_back(static_cast<uint8_t>(n & 0xFF));
    }
  };
  put_len(name.size());
  put_len(value.size());
  buf.insert(buf.end(), name.begin(), name.end());
  buf.insert(buf.end(), value.begin(), value.end());
}

class Client {
public:
  Client() = default;
  ~Client() { close_client(); }
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  bool connect_to(const std::string& path) {
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) {
      return false;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    size_t path_len = path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
    addr.sun_path[path_len] = '\0';
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::connect(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    return true;
  }

  bool send_read(const std::string& query) const {
    std::array<uint8_t, 8> begin{};
    begin[0] = 0;
    begin[1] = 1;  // FCGI_RESPONDER
    if (!send_record(fd_, FCGI_BEGIN_REQUEST, 1, begin.data(), begin.size())) {
      return false;
    }
    std::vector<uint8_t> params;
    encode_nv(params, "REQUEST_METHOD", "GET");
    encode_nv(params, "QUERY_STRING", query);
    encode_nv(params, "PATH_INFO", "/r");
    encode_nv(params, "SCRIPT_NAME", "/cgi-bin");
    if (!send_record(fd_, FCGI_PARAMS, 1, params.data(), static_cast<uint16_t>(params.size()))) {
      return false;
    }
    if (!send_record(fd_, FCGI_PARAMS, 1, nullptr, 0)) {
      return false;
    }
    return send_record(fd_, FCGI_STDIN, 1, nullptr, 0);
  }

  [[nodiscard]] bool has_data(int timeout_ms) const {
    if (fd_ < 0) {
      return false;
    }
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN | POLLHUP | POLLERR;
    return ::poll(&pfd, 1, timeout_ms) > 0;
  }

  [[nodiscard]] std::optional<std::string> read_response(int timeout_ms) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string body;
    while (true) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
      if (remaining <= 0) {
        return body.empty() ? std::nullopt : std::optional<std::string>{body};
      }
      if (!has_data(static_cast<int>(remaining))) {
        return body.empty() ? std::nullopt : std::optional<std::string>{body};
      }
      std::array<uint8_t, 8> header{};
      if (!read_exact(header.data(), header.size())) {
        return body.empty() ? std::nullopt : std::optional<std::string>{body};
      }
      const uint16_t len =
          static_cast<uint16_t>((static_cast<uint16_t>(header[4]) << 8) | header[5]);
      const uint8_t padding = header[6];
      std::vector<uint8_t> content(len);
      if (len > 0 && !read_exact(content.data(), len)) {
        return std::nullopt;
      }
      if (padding > 0) {
        std::array<uint8_t, 256> pad{};
        if (!read_exact(pad.data(), padding)) {
          return std::nullopt;
        }
      }
      if (header[1] == FCGI_STDOUT && !content.empty()) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        body.append(reinterpret_cast<const char*>(content.data()), content.size());
      } else if (header[1] == FCGI_END_REQUEST) {
        return body;
      }
    }
  }

  void close_client() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

private:
  bool read_exact(uint8_t* buf, size_t len) const {
    size_t off = 0;
    while (off < len) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      const ssize_t n = ::read(fd_, buf + off, len - off);
      if (n <= 0) {
        return false;
      }
      off += static_cast<size_t>(n);
    }
    return true;
  }

  int fd_ = -1;
};

int status_of(const std::string& response) {
  const auto pos = response.find("Status: ");
  if (pos == std::string::npos) {
    return -1;
  }
  return std::atoi(response.c_str() + pos + 8);
}

bool wait_for_sem(sem_t* sem, int expected, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    int value = -1;
    if (::sem_getvalue(sem, &value) == 0 && value == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  int value = -1;
  ::sem_getvalue(sem, &value);
  return value == expected;
}

template <typename Predicate>
bool wait_for_condition(Predicate&& predicate, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

class LongPollLifecycleTest : public ::testing::Test {
protected:
  static constexpr int kLongpollSlots = 1;
  static constexpr int kWorkers = 2;  // one long-poll slot + one reserved worker

  void SetUp() override {
    if (!sockets_available()) {
      GTEST_SKIP() << "Unix socket creation is blocked by sandbox";
    }
    socket_path_ = make_unique_socket_path();
    ASSERT_FALSE(socket_path_.empty());
    ASSERT_TRUE(cache_.create());
    cache_.publish_bus_status(true, 1000);
    session_id_ = sessions_.create_session(false);
    ASSERT_FALSE(session_id_.empty());

    sem_ = static_cast<sem_t*>(
        ::mmap(nullptr, sizeof(sem_t), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    ASSERT_NE(sem_, MAP_FAILED);
    ASSERT_EQ(::sem_init(sem_, 1, kLongpollSlots), 0);

    router_ = std::make_unique<Router>(bus_, cache_, sessions_, /*longpoll=*/30, "", "knxd",
                                       /*hard=*/30);
    ASSERT_TRUE(server_.listen(socket_path_));
    server_.set_concurrency_semaphore(sem_);
    server_.set_shared_cache(&cache_);
    server_.set_handler(
        [this](const FcgiRequest& req) -> FcgiResponse { return router_->route(req); });

    const pid_t parent_pid = ::getpid();
    for (int i = 0; i < kWorkers; ++i) {
      const pid_t pid = ::fork();
      ASSERT_GE(pid, 0);
      if (pid == 0) {
        (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent_pid) {
          std::_Exit(1);
        }
        (void)::signal(SIGPIPE, SIG_IGN);
        const int rc = server_.run();
        std::_Exit(rc);
      }
      workers_.push_back(pid);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }

  void TearDown() override {
    for (pid_t pid : workers_) {
      ::kill(pid, SIGKILL);
    }
    for (pid_t pid : workers_) {
      int status = 0;
      (void)::waitpid(pid, &status, 0);
    }
    workers_.clear();
    if (sem_ != nullptr && sem_ != MAP_FAILED) {
      ::sem_destroy(sem_);
      ::munmap(sem_, sizeof(sem_t));
      sem_ = nullptr;
    }
    ::unlink(socket_path_.c_str());
  }

  [[nodiscard]] std::string with_session(const std::string& query) const {
    return query + "&s=" + session_id_;
  }

  bool start_poll(Client& client, const std::string& query) {
    const std::string full = with_session(query);
    for (int attempt = 0; attempt < 40; ++attempt) {
      client.close_client();
      if (client.connect_to(socket_path_) && client.send_read(full)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  }

  std::string socket_path_;
  SharedGroupCache cache_;
  SessionStore sessions_;
  std::string session_id_;
  MockBusLink bus_;
  sem_t* sem_ = nullptr;
  FcgiServer server_;
  std::unique_ptr<Router> router_;
  std::vector<pid_t> workers_;
};

}  // namespace

// ================================================================
// U1: closing the client socket frees the worker within < 1 s
// ================================================================
TEST_F(LongPollLifecycleTest, PendingLongPollReleasesWorkerOnClientAbort) {
  Client client;
  ASSERT_TRUE(start_poll(client, "a=1/2/3&t=30"));
  ASSERT_TRUE(wait_for_sem(sem_, 0, 2000)) << "the long-poll should occupy the slot";

  const auto abort_at = std::chrono::steady_clock::now();
  client.close_client();

  ASSERT_TRUE(wait_for_sem(sem_, kLongpollSlots, 1000))
      << "the worker must be released within 1 s of the client abort";
  const auto freed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - abort_at)
                            .count();
  EXPECT_LT(freed_ms, 1000);
  EXPECT_EQ(cache_.active_poll_count(), 0U);
}

// ================================================================
// U2: a new long-poll of the same session is accepted while one is pending
// ================================================================
TEST_F(LongPollLifecycleTest, NewLongPollOfSameSessionIsAcceptedWhileOneIsPending) {
  Client old_client;
  ASSERT_TRUE(start_poll(old_client, "a=1/2/3&t=30"));
  ASSERT_TRUE(wait_for_sem(sem_, 0, 2000));
  ASSERT_TRUE(wait_for_condition([this] { return cache_.active_poll_count() == 1U; }, 1000));

  Client new_client;
  ASSERT_TRUE(start_poll(new_client, "a=1/2/3&t=30"));

  ASSERT_FALSE(new_client.has_data(300)) << "the new long-poll should stay pending";
  const auto old_resp = old_client.read_response(1500);
  ASSERT_TRUE(old_resp.has_value());
  EXPECT_EQ(status_of(*old_resp), 200);
  EXPECT_TRUE(wait_for_condition([this] { return cache_.active_poll_count() == 1U; }, 1000))
      << "only the new poll should remain registered";
  EXPECT_TRUE(wait_for_sem(sem_, 0, 1000)) << "the new poll should own the slot";

  new_client.close_client();
  EXPECT_TRUE(wait_for_sem(sem_, kLongpollSlots, 1000));
}

// ================================================================
// U3 / I2: t=0 always answers 200 in < 100 ms while all long-poll slots are busy
// ================================================================
TEST_F(LongPollLifecycleTest, TZeroAnswersWhileAllLongPollSlotsAreBusy) {
  Client busy;
  ASSERT_TRUE(start_poll(busy, "a=1/2/3&t=30"));
  ASSERT_TRUE(wait_for_sem(sem_, 0, 2000));

  for (int i = 0; i < 5; ++i) {
    Client tzero;
    ASSERT_TRUE(tzero.connect_to(socket_path_));
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(tzero.send_read(with_session("a=1/2/3&t=0")));
    auto resp = tzero.read_response(1000);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    ASSERT_TRUE(resp.has_value()) << "t=0 must always answer";
    EXPECT_EQ(status_of(*resp), 200) << *resp;
    EXPECT_LT(elapsed_ms, 100) << "t=0 must answer in milliseconds, got " << elapsed_ms;
    EXPECT_NE(resp->find("\"i\":"), std::string::npos) << *resp;
    EXPECT_NE(resp->find("\"d\":"), std::string::npos) << *resp;
  }

  busy.close_client();
  EXPECT_TRUE(wait_for_sem(sem_, kLongpollSlots, 1000));
}

// ================================================================
// I1: 50 abort + immediate reconnect cycles, zero 503
// ================================================================
TEST_F(LongPollLifecycleTest, RepeatedAbortAndImmediateReconnectNeverReturns503) {
  constexpr int kCycles = 50;
  int count_503 = 0;

  for (int i = 0; i < kCycles; ++i) {
    Client client;
    ASSERT_TRUE(start_poll(client, "a=1/2/3&t=30")) << "cycle " << i << ": request not accepted";
    ASSERT_TRUE(wait_for_sem(sem_, 0, 2000)) << "cycle " << i << ": poll not pending";

    client.close_client();

    Client next;
    ASSERT_TRUE(start_poll(next, "a=1/2/3&t=30")) << "cycle " << i << ": reconnect failed";

    // Give the superseded worker time to cancel and release its token.  If the
    // reconnect was rejected with 503 its response arrives in that window.
    if (next.has_data(300)) {
      auto resp = next.read_response(500);
      if (resp.has_value()) {
        if (status_of(*resp) == 503) {
          ++count_503;
        }
        ADD_FAILURE() << "cycle " << i << ": unexpected response " << *resp;
      }
    } else {
      EXPECT_EQ(cache_.active_poll_count(), 1U)
          << "cycle " << i << ": reconnect neither pending nor answered";
    }

    next.close_client();
    ASSERT_TRUE(wait_for_sem(sem_, kLongpollSlots, 2000)) << "cycle " << i << ": worker leaked";
  }

  EXPECT_EQ(count_503, 0);
  EXPECT_EQ(cache_.active_poll_count(), 0U);
}

// ================================================================
// I3: frontend reconnect pattern (scaled timing) — every reconnect is served
// ================================================================
TEST_F(LongPollLifecycleTest, FrontendReconnectPatternNeverFails) {
  constexpr int kCycles = 5;
  for (int i = 0; i < kCycles; ++i) {
    Client client;
    ASSERT_TRUE(start_poll(client, "a=1/2/3&t=30"));
    ASSERT_TRUE(wait_for_sem(sem_, 0, 2000));

    // Simulates the quiet-bus period; the full 60 s timeout is covered by the
    // soak script, the backend sees the same abort + reconnect either way.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    client.close_client();

    Client next;
    ASSERT_TRUE(start_poll(next, "a=1/2/3&t=30"));
    if (next.has_data(300)) {
      auto resp = next.read_response(500);
      ASSERT_TRUE(resp.has_value());
      EXPECT_EQ(status_of(*resp), 200) << "cycle " << i << ": unexpected error response " << *resp;
    }
    next.close_client();
    ASSERT_TRUE(wait_for_sem(sem_, kLongpollSlots, 1500));
  }
  EXPECT_EQ(cache_.active_poll_count(), 0U);
}
