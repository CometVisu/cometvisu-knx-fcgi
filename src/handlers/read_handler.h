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
 * @file read_handler.h
 * @brief CometVisu read endpoint handler — shared cache and COMET long-poll.
 *
 * Implements the equivalent of the reference eibread-cgi.c's main loop:
 * subscribes to addresses, reads cached values on first request, then
 * blocks waiting for new data via the shared cache's condition variable.
 *
 * The shared cache (SharedGroupCache) is populated by a dedicated cache
 * reader process that owns the single bus connection of the configured
 * transport.  Workers query the cache directly — no worker ever holds a bus
 * connection of its own.  This ensures a single, authoritative position
 * counter (`i`) across all workers, preventing duplicate delivery and
 * non-monotonic index bugs.
 *
 * Key differences from eibread-cgi:
 *   - Uses a shared-memory cache with process-shared mutex/condvar
 *     instead of per-process caches or knxd's built-in cache.
 *   - For t=0 (read from bus): enqueues GroupValueRead telegrams for uncached
 *     addresses into the shared TX ring and polls for at most about a second
 *     for the answers.  A response that arrives later is delivered by the next
 *     read; the cache reader handles it like any other bus telegram.
 */

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace cvknx {

/// Default duration of a long-poll (`t` absent), in seconds.
///
/// The client re-creates a long-poll after 60 s (its watchdog); the backend
/// waits longer (90 s) so the client normally wins the reconnect race and the
/// backend timeout is only a last resort.
inline constexpr int kDefaultLongPollTimeoutSec = 90;

/// Minimum accepted operational long-poll timeout (seconds).
///
/// Must stay above the client's 60 s watchdog: the watchdog only fires when no
/// response arrives for 60 s.
inline constexpr int kMinLongPollTimeoutSec = 60;

/// Default hard/stale worker release (seconds).
///
/// Bounds any single request, even one whose client vanished behind a proxy
/// that keeps the upstream connection open.  Twice the client's 60 s watchdog.
inline constexpr int kDefaultHardTimeoutSec = 120;

/// Absolute upper bound for a configured wait (seconds).
inline constexpr int kMaxWaitTimeoutSec = 330;

/// Clamp a client supplied wait to @p max_wait_sec (the hard release).
///
/// A value <= 0 is returned unchanged: it means "do not wait at all" (the
/// CometVisu protocol uses `t=0` for "read now" and `t<0` for "cache only").
[[nodiscard]] int clamp_client_wait(int requested_sec, int max_wait_sec = kDefaultHardTimeoutSec);

class BusLink;
class SessionStore;
class SharedGroupCache;

/**
 * @brief Result of a read operation (GET /r).
 */
struct ReadResult {
  /// HTTP status code (200, 400, 401, 404, 503).
  int http_status = 200;
  /// @brief JSON response body (e.g. {"d":{"1/2/3":"42"},"i":141}).
  std::string body;
  /// True if the wait ended because the client disconnected or a newer
  /// long-poll of the same session superseded this one.
  bool cancelled = false;
};

/**
 * @brief Handles CometVisu read requests: `GET /r?s=SESSION&a=ADDRESS&t=TIMEOUT&i=INDEX`
 *
 * This is the most complex handler due to COMET (long-poll) support.
 * The request can block for up to `kMaxClientWaitSec` seconds waiting for a
 * value change, burning zero CPU while blocked on the shared condition
 * variable.
 *
 * Three KNX semantic correctness rules are enforced (see AGENTS.md):
 *   -# No duplicate delivery — values are deduplicated within a response.
 *   -# Immediate delivery — group telegrams wake the handler immediately.
 *   -# Authoritative index — the `i` field always comes from the shared cache.
 */
class ReadHandler {
public:
  /// @param cache Shared cache for group telegrams.
  /// @param knxd  Bus link used to send GroupValueRead on t=0.
  /// @param sessions Session store for `s=` validation.
  /// @param longpoll_timeout_sec Maximum long-poll duration for a request
  ///        without `t`; defaults to 90 s.
  /// @param outage_key JSON key of the outage block (`"knxd"` or `"bus"`).
  /// @param hard_timeout_sec Hard/stale worker release; bounds any wait even
  ///        when the client disappears behind a proxy.  Defaults to 120 s.
  ReadHandler(SharedGroupCache& cache, BusLink& knxd, SessionStore& sessions,
              int longpoll_timeout_sec = kDefaultLongPollTimeoutSec,
              std::string outage_key = "knxd", int hard_timeout_sec = kDefaultHardTimeoutSec);

  ~ReadHandler() = default;

  // Reference members prevent copy/move.
  ReadHandler(const ReadHandler&) = delete;
  ReadHandler& operator=(const ReadHandler&) = delete;
  ReadHandler(ReadHandler&&) = delete;
  ReadHandler& operator=(ReadHandler&&) = delete;

  /// @brief Optional callback that reports whether the requesting client is
  ///        gone.  Checked periodically during the long-poll wait so an aborted
  ///        request releases its worker promptly.  Empty = unknown/never gone.
  using ClientGoneCheck = std::function<bool()>;

  /// @brief Process a read request.
  /// @param query_string Raw QUERY_STRING from FCGI (e.g. "a=1/2/3&t=5&i=140").
  /// @param is_client_gone Optional disconnect check (see FcgiRequest).
  /// @return ReadResult with HTTP status code and JSON body.
  [[nodiscard]] ReadResult handle(std::string_view query_string,
                                  const ClientGoneCheck& is_client_gone = ClientGoneCheck{});

private:
  SharedGroupCache& cache_;  // NOLINT — shared cache for group telegrams
  BusLink& knxd_;            // NOLINT — for sending GroupValueRead on t=0
  SessionStore& sessions_;   // NOLINT
  int longpoll_timeout_sec_;
  std::string outage_key_;
  int hard_timeout_sec_;

  /// Parse a whole-number request parameter (`t` or `i`).
  ///
  /// Both use the same syntax, so one parser serves them; anything that is not
  /// a complete decimal number (including "", "5x", "1.5") yields
  /// std::nullopt and lets the caller decide whether that is a client error
  /// (`t`) or simply "not provided" (`i`).
  [[nodiscard]] static std::optional<int> parse_int_parameter(std::string_view text);
};

}  // namespace cvknx
