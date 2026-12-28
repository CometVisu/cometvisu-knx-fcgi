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

#pragma once

/**
 * @file client_connection.h
 * @brief Detect whether a FastCGI client (web server / proxy) has gone away.
 *
 * Long-poll reads block a whole worker process (and a shared semaphore token)
 * while waiting for bus data.  When the HTTP client aborts the request, the
 * web server closes the FastCGI connection; without this check the worker would
 * keep waiting for the full long-poll timeout (up to 90 s) and a burst of
 * aborted requests could exhaust the worker pool — every new read would then
 * answer 503 {"error":"all workers busy"}.
 */

namespace cvknx {

/// @brief Check (without blocking) whether the peer of a FastCGI connection
///        has closed its side.
///
/// Only real connection teardown is reported as "gone": the poll is interested
/// in POLLRDHUP/POLLHUP/POLLERR/POLLNVAL.  Plain pending bytes (`POLLIN`) are
/// deliberately ignored, because after FCGX_Accept_r() the socket buffer can
/// still hold the request's FCGI_STDIN end record.  Treating that as a
/// disconnect would abort every long-poll immediately.
///
/// @param fd The FastCGI connection file descriptor (FCGX_Request::ipcFd).
///           A negative value means "no connection" and returns false.
/// @return true if the peer closed the connection (or it errored).
[[nodiscard]] bool is_fcgi_client_gone(int fd);

}  // namespace cvknx
