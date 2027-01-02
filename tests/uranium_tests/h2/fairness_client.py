#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Net thread fairness client: bulk downloads read as fast as they can; probes time small requests at a steady rate.

A probe that waits for the one before it counts its latency from when it was due, so a stall counts against every probe
it delays; otherwise latency counts from the send, so the client's own wake-up lag stays out.

Roles, by option, on one connection:
* --bulk PATH: fetch PATH again and again until --stop-file exists, or --count times; print STARTED once its body flows.
* --probe PATH: once --start-file exists, request PATH every --interval-ms for --duration seconds, one at a time; then print
  PROBES_DONE.
* Both, with --proto h2: probe streams share the bulk streams' connection.
* --bulk-streams N, with --proto h2: keep N bulk fetches in flight on concurrent streams.

Every response is read in full as it arrives. Results are printed as key=value lines.
"""

import argparse
import math
import os
import re
import select
import socket
import ssl
import sys
import time

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import ConnectionTerminated, DataReceived, ResponseReceived, StreamEnded, StreamReset
from h2.settings import SettingCodes

HOST = "fair.example"
READ_SIZE = 1024 * 1024
IDLE_LIMIT_S = 30.0
# Start- and stop-file poll period: it delays when the schedule starts, never a probe's timing.
FILE_POLL_S = 0.01


def connect(port: int, use_tls: bool, alpn: str) -> socket.socket:
    # No SO_RCVBUF: setting it disables autotuning, which grows the buffer to tcp_rmem's maximum.
    sock = socket.create_connection(("127.0.0.1", port), timeout=IDLE_LIMIT_S)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if not use_tls:
        return sock
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.set_alpn_protocols([alpn])
    sock = context.wrap_socket(sock, server_hostname=HOST)
    assert sock.selected_alpn_protocol() == alpn, f"ALPN selected {sock.selected_alpn_protocol()}"
    return sock


def wait_for_file(path: str | None) -> None:
    deadline = time.monotonic() + IDLE_LIMIT_S
    while path and not os.path.exists(path):
        assert time.monotonic() < deadline, f"{path} never appeared"
        time.sleep(FILE_POLL_S)


def percentile(samples: list[float], fraction: float) -> float:
    ordered = sorted(samples)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


class Report:
    def __init__(self) -> None:
        self.bulk_bytes = 0
        self.bulk_fetches = 0
        self.bulk_started = 0.0
        self.bulk_ended = 0.0
        self.latencies: list[float] = []

    def print(self) -> None:
        if self.bulk_fetches or self.bulk_bytes:
            print(f"bulk_bytes={self.bulk_bytes}")
            print(f"bulk_fetches={self.bulk_fetches}")
            print(f"bulk_us={int((self.bulk_ended - self.bulk_started) * 1e6)}")
        if self.latencies:
            print(f"probes={len(self.latencies)}")
            for name, fraction in (("p50", 0.5), ("p99", 0.99), ("max", 1.0)):
                print(f"probe_{name}_us={int(percentile(self.latencies, fraction) * 1e6)}")
        sys.stdout.flush()


class Schedule:
    """Probe send times: every interval from the start, or at once when the previous probe ends late."""

    def __init__(self, interval: float, duration: float) -> None:
        self.interval = interval
        self.start = time.monotonic()
        self.end = self.start + duration
        self.due = self.start

    def next(self) -> None:
        self.due += self.interval

    def done(self) -> bool:
        return self.due >= self.end


class H1:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.buffer = bytearray(READ_SIZE)
        self.view = memoryview(self.buffer)

    def fetch(self, path: str, report: Report | None = None) -> int:
        """GET @a path and read the whole body; count it in @a report as bulk."""
        self.sock.sendall(f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\n\r\n".encode())
        head = b""
        while b"\r\n\r\n" not in head:
            data = self.sock.recv(65536)
            assert data, "ATS closed the connection before the response headers"
            head += data
        header, _, body = head.partition(b"\r\n\r\n")
        status = header.split(b"\r\n", 1)[0].split()
        assert len(status) > 1 and status[1] == b"200", f"{path}: {header!r}"
        found = re.search(rb"(?im)^content-length:\s*(\d+)", header)
        assert found, f"{path}: no Content-Length: {header!r}"
        length = int(found.group(1))
        assert len(body) <= length, f"{path}: {len(body) - length} bytes after the body"
        received = len(body)
        if report is not None and not report.bulk_started:
            report.bulk_started = time.monotonic()
            print("STARTED", flush=True)
        while received < length:
            n = self.sock.recv_into(self.view, min(READ_SIZE, length - received))
            assert n, f"{path}: ATS closed the connection after {received} of {length} bytes"
            received += n
            if report is not None:
                report.bulk_bytes += n
        if report is not None:
            report.bulk_bytes += len(body)
            report.bulk_fetches += 1
            report.bulk_ended = time.monotonic()
        return length

    def bulk(self, path: str, count: int, stop_file: str | None, report: Report) -> None:
        while (count and report.bulk_fetches < count) or (not count and not (stop_file and os.path.exists(stop_file))):
            self.fetch(path, report)

    def probe(self, path: str, schedule: Schedule, report: Report) -> None:
        while not schedule.done():
            delay = schedule.due - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            start = schedule.due if delay <= 0 else time.monotonic()
            self.fetch(path)
            report.latencies.append(time.monotonic() - start)
            schedule.next()


class H2:
    def __init__(self, sock: socket.socket, scheme: str, window: int, connection_window: int) -> None:
        self.sock = sock
        self.scheme = scheme
        self.conn = H2Connection(config=H2Configuration(client_side=True, header_encoding="utf-8"))
        self.conn.initiate_connection()
        # The stream window caps the bulk DATA in flight ahead of a probe; the connection window leaves room for the probe.
        self.conn.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: window})
        self.conn.increment_flow_control_window(connection_window - 65535)
        self.flush()
        self.last_read = time.monotonic()

    def flush(self) -> None:
        wire = self.conn.data_to_send()
        if wire:
            self.sock.sendall(wire)

    def request(self, path: str) -> int:
        stream_id = self.conn.get_next_available_stream_id()
        headers = [(":method", "GET"), (":scheme", self.scheme), (":authority", HOST), (":path", path)]
        self.conn.send_headers(stream_id, headers, end_stream=True)
        self.flush()
        return stream_id

    def pump(self, timeout: float) -> list[object]:
        """Read what arrives within @a timeout and return its events; window updates go out at once."""
        pending = isinstance(self.sock, ssl.SSLSocket) and self.sock.pending() > 0
        if not pending and not select.select([self.sock], [], [], max(0.0, timeout))[0]:
            assert time.monotonic() - self.last_read < IDLE_LIMIT_S, f"nothing from ATS for {IDLE_LIMIT_S} s"
            return []
        data = self.sock.recv(READ_SIZE)
        assert data, "ATS closed the connection"
        self.last_read = time.monotonic()
        events = self.conn.receive_data(data)
        for event in events:
            assert not isinstance(event, StreamReset), f"stream {event.stream_id} reset: {event.error_code}"
            assert not isinstance(event, ConnectionTerminated), f"unexpected GOAWAY: {event.error_code}"
            if isinstance(event, ResponseReceived):
                status = dict(event.headers).get(":status")
                assert status == "200", f"stream {event.stream_id}: status {status}"
            elif isinstance(event, DataReceived):
                self.conn.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
        self.flush()
        return events

    def run(self, args: argparse.Namespace, report: Report) -> None:
        """Run the bulk and probe roles together on this connection, each read as its frames arrive."""
        bulk_streams = {self.request(args.bulk) for _ in range(args.bulk_streams)} if args.bulk else set()
        bulk_stopping = not args.bulk
        schedule: Schedule | None = None
        probe_stream = 0
        probe_start = 0.0
        probe_ended = 0.0
        probes_done = not args.probe
        next_file_check = 0.0
        while not (probes_done and not bulk_streams):
            now = time.monotonic()
            if now >= next_file_check:
                next_file_check = now + FILE_POLL_S
                if args.bulk and not bulk_stopping and args.stop_file and os.path.exists(args.stop_file):
                    bulk_stopping = True
                if args.probe and schedule is None and (not args.start_file or os.path.exists(args.start_file)):
                    schedule = Schedule(args.interval_ms / 1000, args.duration)
            if schedule is not None and not probes_done and probe_stream == 0:
                if schedule.done():
                    probes_done = True
                    print("PROBES_DONE", flush=True)
                    continue
                if now >= schedule.due:
                    probe_start = schedule.due if probe_ended >= schedule.due else time.monotonic()
                    probe_stream = self.request(args.probe)
            timeout = FILE_POLL_S
            if schedule is not None and probe_stream == 0 and not probes_done:
                timeout = min(timeout, schedule.due - now)
            for event in self.pump(timeout):
                if isinstance(event, DataReceived) and event.stream_id in bulk_streams:
                    if not report.bulk_started:
                        report.bulk_started = time.monotonic()
                        print("STARTED", flush=True)
                    report.bulk_bytes += len(event.data)
                elif isinstance(event, StreamEnded) and event.stream_id == probe_stream:
                    probe_ended = time.monotonic()
                    report.latencies.append(probe_ended - probe_start)
                    probe_stream = 0
                    schedule.next()
                elif isinstance(event, StreamEnded) and event.stream_id in bulk_streams:
                    bulk_streams.discard(event.stream_id)
                    report.bulk_fetches += 1
                    report.bulk_ended = time.monotonic()
                    counted = args.count and report.bulk_fetches + len(bulk_streams) >= args.count
                    if not bulk_stopping and not counted:
                        bulk_streams.add(self.request(args.bulk))
        self.conn.close_connection()
        self.flush()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("port", type=int)
    parser.add_argument("--proto", choices=("h1", "h2"), required=True)
    parser.add_argument("--tls", action="store_true")
    parser.add_argument("--bulk", help="path to fetch repeatedly")
    parser.add_argument("--count", type=int, default=0, help="bulk fetches, 0 for until --stop-file")
    parser.add_argument("--stop-file", help="end the bulk role, after its current fetch, once this file exists")
    parser.add_argument("--probe", help="path to probe")
    parser.add_argument("--start-file", help="start probing once this file exists")
    parser.add_argument("--interval-ms", type=float, default=10)
    parser.add_argument("--duration", type=float, default=5)
    parser.add_argument("--bulk-streams", type=int, default=1, help="concurrent HTTP/2 bulk fetches")
    parser.add_argument("--window", type=int, default=1024 * 1024, help="HTTP/2 SETTINGS_INITIAL_WINDOW_SIZE")
    parser.add_argument("--connection-window", type=int, default=64 * 1024 * 1024, help="HTTP/2 connection window")
    args = parser.parse_args()
    if not args.bulk and not args.probe:
        sys.exit("--bulk or --probe is required")
    if args.proto == "h1" and (args.bulk and args.probe or args.bulk_streams != 1):
        sys.exit("HTTP/1.1 runs one role and one fetch at a time per connection")

    report = Report()
    sock = connect(args.port, args.tls, "h2" if args.proto == "h2" else "http/1.1")
    if args.proto == "h2":
        H2(sock, "https" if args.tls else "http", args.window, args.connection_window).run(args, report)
    elif args.bulk:
        H1(sock).bulk(args.bulk, args.count, args.stop_file, report)
    else:
        wait_for_file(args.start_file)
        H1(sock).probe(args.probe, Schedule(args.interval_ms / 1000, args.duration), report)
        print("PROBES_DONE", flush=True)
    sock.close()
    report.print()


if __name__ == "__main__":
    main()
