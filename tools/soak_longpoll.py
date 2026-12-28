#!/usr/bin/env python3
# Copyright (C) 2026 Christian Mayer and the CometVisu contributors
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
"""Soak / performance checks for the long-poll worker lifecycle (issue #1594).

Runs the real backend binary against a tiny fake eibd socket and exercises:

  P1  200 abort + immediate reconnect cycles -> zero 503, stable worker pool
  P2  100 concurrent long-polls on a quiet bus, each periodically aborted and
      reconnected -> every client served, zero 503
  I3  frontend reconnect pattern (abort, reconnect) repeated 5x -> zero 503

Default timings match the task description (P2 runs 5 minutes with a 60 s
reconnect).  Use ``--quick`` for a fast local smoke run.
"""

import argparse
import errno
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

# ---- Minimal eibd protocol server (handles EIB_OPEN_GROUPCON only) ---------

EIB_OPEN_GROUPCON = 0x0026


class FakeKnxd:
    """Accepts eibd connections and acknowledges EIB_OPEN_GROUPCON."""

    def __init__(self, path):
        self.path = path
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._sock.bind(path)
        self._sock.listen(256)
        self._sock.settimeout(0.2)
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()

    def _accept_loop(self):
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    @staticmethod
    def _recv_exact(conn, n):
        buf = b""
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                return None
            buf += chunk
        return buf

    def _serve(self, conn):
        try:
            while not self._stop.is_set():
                hdr = self._recv_exact(conn, 2)
                if hdr is None:
                    return
                (length,) = struct.unpack(">H", hdr)
                payload = self._recv_exact(conn, length) if length else b""
                if payload is None:
                    return
                if len(payload) >= 2:
                    (msg_type,) = struct.unpack(">H", payload[0:2])
                    if msg_type == EIB_OPEN_GROUPCON:
                        # [length=2][EIB_OPEN_GROUPCON]
                        conn.sendall(struct.pack(">HH", 2, EIB_OPEN_GROUPCON))
        except OSError:
            pass
        finally:
            conn.close()

    def close(self):
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass


# ---- Minimal FastCGI client ------------------------------------------------


def _nv(name, value):
    nb, vb = name.encode(), value.encode()
    out = b""
    for n in (len(nb), len(vb)):
        if n < 128:
            out += bytes([n])
        else:
            out += struct.pack(">I", n | 0x80000000)
    return out + nb + vb


def _record(rtype, req_id, body=b""):
    hdr = struct.pack(">BBHHBB", 1, rtype, req_id, len(body), 0, 0)
    return hdr + body


class FcgiClient:
    def __init__(self, path, request_id=1):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.request_id = request_id
        self._buf = b""

    def send_get(self, query, path="/r"):
        params = b"".join(
            [
                _nv("REQUEST_METHOD", "GET"),
                _nv("QUERY_STRING", query),
                _nv("PATH_INFO", path),
                _nv("SCRIPT_NAME", "/cgi-bin"),
            ]
        )
        msg = (
            _record(1, self.request_id, struct.pack(">HBxxxxx", 1, 0))
            + _record(4, self.request_id, params)
            + _record(4, self.request_id, b"")
            + _record(5, self.request_id, b"")
        )
        self.sock.sendall(msg)

    def has_data(self, timeout=0.0):
        r, _, _ = select.select([self.sock], [], [], timeout)
        return bool(r)

    def read_response(self, timeout=1.0):
        """Read until FCGI_END_REQUEST or timeout; returns text or None."""
        deadline = time.monotonic() + timeout
        out = b""
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return out.decode(errors="replace") if out else None
            r, _, _ = select.select([self.sock], [], [], remaining)
            if not r:
                return out.decode(errors="replace") if out else None
            chunk = self.sock.recv(65536)
            if not chunk:
                return out.decode(errors="replace") if out else None
            self._buf += chunk
            while len(self._buf) >= 8:
                version, rtype, req_id, clen, pad, _ = struct.unpack(
                    ">BBHHBB", self._buf[:8]
                )
                total = 8 + clen + pad
                if len(self._buf) < total:
                    break
                body = self._buf[8 : 8 + clen]
                self._buf = self._buf[total:]
                if rtype == 6:  # FCGI_STDOUT
                    out += body
                elif rtype == 3:  # FCGI_END_REQUEST
                    return out.decode(errors="replace")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def status_of(response):
    if not response:
        return None
    marker = "Status: "
    idx = response.find(marker)
    if idx < 0:
        return None
    return int(response[idx + len(marker) : idx + len(marker) + 3])


def login(fcgi_path):
    """Create a session through /l and return its id."""
    c = FcgiClient(fcgi_path)
    try:
        # Credentials are not validated; their presence only selects a real
        # per-client session instead of the shared anonymous id "0".
        c.send_get("u=soak&p=soak", path="/l")
        resp = c.read_response(3.0) or ""
    finally:
        c.close()
    match = re.search(r'"s":"([^"]+)"', resp)
    if not match:
        raise RuntimeError(f"login failed: {resp!r}")
    return match.group(1)


def wait_backend_ready(fcgi_path, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(fcgi_path):
            try:
                c = FcgiClient(fcgi_path)
                c.send_get("a=1/2/3&t=0&s=0")
                resp = c.read_response(1.0)
                c.close()
                if status_of(resp) == 200:
                    return True
            except OSError:
                pass
        time.sleep(0.05)
    return False


def child_count(pid):
    try:
        with open(f"/proc/{pid}/task/{pid}/children", "r") as f:
            return len(f.read().split())
    except OSError:
        return -1


# ---- Checks ----------------------------------------------------------------


def check_p1(fcgi_path, cycles, max_retries=20):
    print(f"P1: {cycles} abort + immediate reconnect cycles ...")
    failures = 0
    session = login(fcgi_path)
    for i in range(cycles):
        client = None
        for _ in range(max_retries):
            try:
                client = FcgiClient(fcgi_path)
                client.send_get(f"a=1/2/3&s={session}")
                break
            except OSError:
                if client:
                    client.close()
                client = None
                time.sleep(0.01)
        if client is None:
            print(f"  cycle {i}: could not connect")
            failures += 1
            continue
        # Let the worker pick the request up and start long-polling.
        if client.has_data(0.02):
            resp = client.read_response(0.5)
            code = status_of(resp)
            if code == 503:
                print(f"  cycle {i}: 503 {resp!r}")
                failures += 1
        client.close()
    print(f"P1: failures={failures}")
    return failures == 0


def check_p2(fcgi_path, clients_count, duration_s, reconnect_s):
    print(
        f"P2: {clients_count} concurrent long-polls for {duration_s}s "
        f"(reconnect every {reconnect_s}s) ..."
    )
    clients = []
    sessions = []
    failures = 0
    try:
        for i in range(clients_count):
            sid = login(fcgi_path)
            sessions.append(sid)
            c = FcgiClient(fcgi_path)
            c.send_get(f"a=1/2/3&s={sid}")
            clients.append(c)

        end = time.monotonic() + duration_s
        next_reconnect = time.monotonic() + reconnect_s

        while time.monotonic() < end:
            now = time.monotonic()
            # Check for unexpected responses (a pending long-poll sends none).
            for i, c in enumerate(clients):
                if c.has_data(0.0):
                    resp = c.read_response(0.5)
                    code = status_of(resp)
                    failures += 1
                    print(f"  client {i}: unexpected response status={code} body={resp!r}")
                    # Replace the connection so an EOF is only counted once.
                    c.close()
                    try:
                        nc = FcgiClient(fcgi_path)
                        nc.send_get(f"a=1/2/3&s={sessions[i]}")
                        clients[i] = nc
                    except OSError:
                        pass
            if now >= next_reconnect:
                # Frontend-style abort + immediate reconnect for every client.
                # Real panels reconnect with jitter, not all in one instant;
                # stagger the burst so the pool only sees a transient overlap.
                spread = min(reconnect_s * 0.1, 5.0)
                per_client = spread / max(1, len(clients))
                for i, c in enumerate(clients):
                    c.close()
                    try:
                        nc = FcgiClient(fcgi_path)
                        nc.send_get(f"a=1/2/3&s={sessions[i]}")
                        clients[i] = nc
                    except OSError as exc:
                        failures += 1
                        print(f"  client {i}: reconnect failed: {exc}")
                    time.sleep(per_client)
                next_reconnect = time.monotonic() + reconnect_s
            time.sleep(0.05)
    finally:
        for c in clients:
            c.close()
    print(f"P2: failures={failures}")
    return failures == 0


def check_i3(fcgi_path, cycles, interval_s):
    print(f"I3: frontend reconnect pattern x{cycles} (interval {interval_s}s) ...")
    failures = 0
    session = login(fcgi_path)
    for i in range(cycles):
        try:
            c = FcgiClient(fcgi_path)
            c.send_get(f"a=1/2/3&s={session}")
            if c.has_data(min(interval_s, 0.2)):
                resp = c.read_response(0.5)
                if status_of(resp) == 503:
                    failures += 1
                    print(f"  cycle {i}: 503")
            time.sleep(interval_s)
            c.close()
        except OSError as exc:
            failures += 1
            print(f"  cycle {i}: {exc}")
    print(f"I3: failures={failures}")
    return failures == 0


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--binary",
        default=os.environ.get(
            "CVKNXD_BINARY", os.path.join(root, "build/src/cometvisu-knx-fcgi")
        ),
    )
    parser.add_argument("--p1-cycles", type=int, default=200)
    parser.add_argument("--p2-clients", type=int, default=100)
    parser.add_argument("--p2-seconds", type=float, default=300.0)
    parser.add_argument("--p2-reconnect", type=float, default=60.0)
    parser.add_argument("--i3-cycles", type=int, default=5)
    parser.add_argument("--i3-interval", type=float, default=60.0)
    parser.add_argument(
        "--quick",
        action="store_true",
        help="short timings for a smoke run (not the full soak)",
    )
    args = parser.parse_args()

    if args.quick:
        args.p2_seconds = 5.0
        args.p2_reconnect = 1.0
        args.i3_interval = 1.0

    if not os.path.exists(args.binary):
        print(f"backend binary not found: {args.binary}", file=sys.stderr)
        return 2

    tmpdir = tempfile.mkdtemp(prefix="cvknxd-soak-")
    knxd_path = os.path.join(tmpdir, "knxd.sock")
    fcgi_path = os.path.join(tmpdir, "fcgi.sock")

    fake = FakeKnxd(knxd_path)
    env = os.environ.copy()
    env.update(
        {
            "KNX_TRANSPORT": "knxd",
            "FCGI_SOCKET": fcgi_path,
            "KNXD_SOCKET": knxd_path,
            # Size the pool above the client count so the short-request reserve
            # and same-session supersede absorb the reconnect overlap.
            "FCGI_WORKERS": str(min(256, max(16, args.p2_clients + 16))),
            "LONGPOLL_TIMEOUT_SEC": "90",
            "LONGPOLL_HARD_TIMEOUT_SEC": "120",
        }
    )
    backend = subprocess.Popen(
        [args.binary],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    try:
        if not wait_backend_ready(fcgi_path, timeout=15.0):
            print("backend never became ready", file=sys.stderr)
            return 1

        baseline_children = child_count(backend.pid)
        ok = True
        ok = check_p1(fcgi_path, args.p1_cycles) and ok
        ok = check_i3(fcgi_path, args.i3_cycles, args.i3_interval) and ok
        ok = check_p2(fcgi_path, args.p2_clients, args.p2_seconds, args.p2_reconnect) and ok

        # A t=0 probe must still answer quickly after all that.
        t0 = FcgiClient(fcgi_path)
        start = time.monotonic()
        t0.send_get("a=1/2/3&t=0&s=0")
        resp = t0.read_response(1.0)
        elapsed_ms = (time.monotonic() - start) * 1000
        t0.close()
        if status_of(resp) != 200 or elapsed_ms >= 100:
            print(f"t=0 probe failed: status={status_of(resp)} elapsed={elapsed_ms:.1f}ms")
            ok = False

        after_children = child_count(backend.pid)
        print(f"worker/child count: before={baseline_children} after={after_children}")
        if baseline_children != after_children:
            print("child process count changed (worker leak?)", file=sys.stderr)
            ok = False
        return 0 if ok else 1
    finally:
        try:
            os.killpg(backend.pid, signal.SIGTERM)
        except OSError:
            pass
        try:
            backend.wait(timeout=5)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(backend.pid, signal.SIGKILL)
            except OSError:
                pass
            backend.wait()
        fake.close()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
