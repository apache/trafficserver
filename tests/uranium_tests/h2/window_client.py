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
"""Drive HTTP/2 responses through flow-control windows set by the client and check how ATS sends against them."""

import re
import socket
import struct
import sys
import time
from collections.abc import Callable
from pathlib import Path

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.errors import ErrorCodes
from h2.events import ConnectionTerminated, DataReceived, Event, PingAckReceived, ResponseReceived, StreamEnded
from h2.settings import SettingCodes
from hyperframe.frame import FRAMES

MAX_WINDOW = 2**31 - 1  # RFC 9113 6.9.1.
DEFAULT_WINDOW = 65535  # RFC 9113 6.9.2: initial connection and stream windows, whatever ATS's receive windows.
FRAME_HEADER = 9  # RFC 9113 4.1.
BLOCK = 16384  # RFC 9113 6.5.2: initial SETTINGS_MAX_FRAME_SIZE.
SMALL_LENGTH = DEFAULT_WINDOW - BLOCK  # /small: empties the default connection window after BLOCK bytes of /body.
SOCKET_BUFFER = 65536  # slow_reader: the client's SO_RCVBUF and ATS's send buffer.
LARGE_LENGTH = 64 * SOCKET_BUFFER  # /large: fills both socket buffers and ATS's session write buffer many times over.
STREAM_ID = 1
TIMEOUT = 5.0
REFRESH = 4096  # A WINDOW_UPDATE increment below BLOCK, as clients that refresh every few KiB send.
FLAPS = 4  # Reopens of each kind in flapping.

REDRIVE = "Flow-control re-drive"
# ATS's http2_con debug line for each kind of reopen.
REDRIVE_LINES = {
    "stream_update": f"{REDRIVE}: stream window reopened by WINDOW_UPDATE",
    "connection_update": f"{REDRIVE}: connection window reopened by WINDOW_UPDATE",
    "settings": f"{REDRIVE}: stream window reopened by SETTINGS",
}
NOT_WRITE_AVAIL = "Not write avail"


def redrive_mismatches(log: str, report: str) -> list[str]:
    """Compare ATS's re-drive lines with the reopens a peer reported as "reopened <kind>=<count>".

    :param log: traffic.out with http2_con debug enabled.
    :param report: The peer's output.
    :returns: One message per kind whose count differs or is missing; else one if other re-drive lines appear.
    """
    lines = [line for line in log.splitlines() if REDRIVE in line]
    mismatches = []
    reported = 0
    for kind, text in REDRIVE_LINES.items():
        match = re.search(rf"^reopened {kind}=(\d+)$", report, re.MULTILINE)
        if not match:
            mismatches.append(f"no reopened {kind} count in:\n{report}")
            continue
        reported += int(match[1])
        found = [line for line in lines if text in line]
        if len(found) != int(match[1]):
            mismatches.append(f"{len(found)} '{text}' lines, {match[1]} reopens:\n" + "\n".join(found))
    if not mismatches and len(lines) != reported:
        mismatches.append(f"{len(lines)} '{REDRIVE}' lines, {reported} reopens:\n" + "\n".join(lines))
    return mismatches


class Client:
    """A minimal HTTP/2 client that never sends WINDOW_UPDATE unless told to.

    update_stream(), update_connection() and settings() count each frame that reopens one of ATS's send windows, as
    ATS's re-drive lines do: a connection WINDOW_UPDATE to a window <= 0; a stream WINDOW_UPDATE taking a window from
    <= 0 to > 0 while the connection window is > 0; a SETTINGS frame doing so for any stream. ATS's windows are the
    client's (credit less bytes received) less any DATA in flight, which the windows and bodies bound. A frame whose
    count the bounds leave open raises: the scenario must drain or sync first.
    """

    def __init__(self, port: int, body: int, traffic_out: Path, rcvbuf: int = 0) -> None:
        """Connect to ATS on the loopback address.

        :param port: The port ATS listens on for HTTP/2 over cleartext.
        :param body: The length of the /body response in bytes.
        :param traffic_out: ATS's traffic.out, which slow_reader reads for the session write buffer filling.
        :param rcvbuf: The socket receive buffer in bytes; 0 keeps the system default.
        """
        self.traffic_out = traffic_out
        self.conn = H2Connection(config=H2Configuration(client_side=True, header_encoding="utf-8"))
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        if rcvbuf:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.sock.settimeout(TIMEOUT)
        self.sock.connect(("127.0.0.1", port))
        self.lengths: dict[str, int] = {"/body": body, "/small": SMALL_LENGTH, "/large": LARGE_LENGTH}
        self.status: dict[int, str | None] = {}
        self.bytes: dict[int, int] = {}
        self.ended_streams: set[int] = set()
        self.terminated: int | None = None
        self.pending = b""
        self.ping_acks: set[bytes] = set()
        self.next_ping = 0
        self.initial_window = DEFAULT_WINDOW
        self.connection_credit = DEFAULT_WINDOW
        self.credit: dict[int, int] = {}
        self.length: dict[int, int] = {}
        self.reopened: dict[str, int] = {kind: 0 for kind in REDRIVE_LINES}
        self.open_updates = 0

    @property
    def received(self) -> int:
        return self.bytes.get(STREAM_ID, 0)

    @property
    def total_received(self) -> int:
        return sum(self.bytes.values())

    @property
    def ended(self) -> bool:
        return STREAM_ID in self.ended_streams

    def flush(self) -> None:
        wire = self.conn.data_to_send()
        if wire:
            self.sock.sendall(wire)

    def handle(self, event: Event) -> None:
        """Record what one h2 event says about a stream or the connection.

        :param event: An event h2 parsed from ATS's frames.
        """
        if isinstance(event, ResponseReceived):
            self.status[event.stream_id] = dict(event.headers).get(":status")
        elif isinstance(event, DataReceived):
            # Not acknowledged: the scenario controls every window increment.
            self.bytes[event.stream_id] = self.bytes.get(event.stream_id, 0) + len(event.data)
        elif isinstance(event, StreamEnded):
            self.ended_streams.add(event.stream_id)
        elif isinstance(event, ConnectionTerminated):
            self.terminated = event.error_code
        elif isinstance(event, PingAckReceived):
            self.ping_acks.add(event.ping_data)

    def _timed_out(self, what: str) -> AssertionError:
        """Build the error for a wait that ran out of time, with what each stream had received.

        :param what: What the caller was waiting for.
        """
        return AssertionError(f"timed out waiting for {what}: received={self.bytes} ended={self.ended_streams}")

    def pump(self, until: Callable[[], bool], what: str, timeout: float = TIMEOUT) -> None:
        """Read and handle frames from ATS until the wait is over.

        :param until: Returns whether the wait is over.
        :param what: What the caller waits for, named in a timeout error.
        :param timeout: How long to wait in all, in seconds.
        """
        deadline = time.monotonic() + timeout
        while not until():
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise self._timed_out(what)
            self.sock.settimeout(remaining)
            try:
                data = self.sock.recv(65535)
            except TimeoutError:
                raise self._timed_out(what) from None
            if not data:
                if until():
                    return
                raise AssertionError(f"ATS closed the connection while waiting for {what}")
            self.receive(data)
            self.flush()

    def receive(self, data: bytes) -> None:
        """Pass each whole frame to h2 in turn; log, but do not pass, any after a GOAWAY.

        :param data: Bytes read from ATS, possibly ending mid-frame.
        """
        self.pending += data
        while len(self.pending) >= FRAME_HEADER:
            end = FRAME_HEADER + int.from_bytes(self.pending[:3], "big")
            if len(self.pending) < end:
                return
            frame, self.pending = self.pending[:end], self.pending[end:]
            if self.terminated is not None:
                # Frames after the GOAWAY are logged, not parsed.
                kind = FRAMES.get(frame[3])
                stream_id = int.from_bytes(frame[5:9], "big") & 0x7FFFFFFF
                print(
                    f"after GOAWAY: {kind.__name__ if kind else frame[3]} stream={stream_id} length={end - FRAME_HEADER}",
                    flush=True,
                )
                continue
            for event in self.conn.receive_data(frame):
                self.handle(event)

    def sync(self) -> None:
        """Wait until ATS has processed everything sent so far."""
        token = self.next_ping.to_bytes(8, "big")
        self.next_ping += 1
        self.conn.ping(token)
        self.flush()
        self.pump(lambda: token in self.ping_acks, "PING ACK")

    def start(self, initial_window: int, connection_window: int = DEFAULT_WINDOW) -> None:
        """Send the preface and SETTINGS, raise the connection window if asked, then wait for ATS to process them.

        :param initial_window: The stream window ATS sends against, in bytes.
        :param connection_window: The connection window ATS sends against, in bytes; at least the default.
        """
        self.conn.initiate_connection()
        self.flush()
        self.settings(initial_window)
        if connection_window > DEFAULT_WINDOW:
            self.update_connection(connection_window - DEFAULT_WINDOW)
        self.sync()

    def request(self, stream_id: int = STREAM_ID, path: str = "/body") -> None:
        """Send a GET and wait for its 200 response headers.

        :param stream_id: The stream to open.
        :param path: The request path.
        """
        self.credit[stream_id] = self.initial_window
        self.length[stream_id] = self.lengths[path]
        self.conn.send_headers(
            stream_id, [(":method", "GET"), (":scheme", "http"), (":authority", "window.example"), (":path", path)], end_stream=True
        )
        self.flush()
        self.pump(lambda: stream_id in self.status, f"response headers on stream {stream_id}")
        assert self.status[stream_id] == "200", f"unexpected status {self.status[stream_id]} on stream {stream_id}"

    def wait_until_blocked(self, expected: int, stream_id: int = STREAM_ID) -> None:
        """Receive exactly the open window, which ATS has then used up.

        :param expected: The bytes the open window allows on the stream; must be positive.
        :param stream_id: The stream to receive on.
        """
        assert expected > 0, "an empty window gives no sign that the body has reached ATS"
        self.pump(
            lambda: self.bytes.get(stream_id, 0) >= expected or stream_id in self.ended_streams, f"{expected} bytes on {stream_id}"
        )
        self.sync()
        received = self.bytes.get(stream_id, 0)
        assert received == expected, f"stream {stream_id} received {received} bytes, window allowed {expected}"

    def send_initial_window_settings(self, *values: int) -> None:
        """Send one SETTINGS frame with each INITIAL_WINDOW_SIZE in turn, uncounted; h2 applies only the last.

        :param values: The INITIAL_WINDOW_SIZE values, in frame order.
        """
        self.flush()
        self.conn.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: values[-1]})
        self.conn.data_to_send()  # Replaced by the raw frame.
        payload = b"".join(struct.pack(">HI", SettingCodes.INITIAL_WINDOW_SIZE, value) for value in values)
        header = struct.pack(">I", len(payload))[1:] + bytes([0x4, 0x0]) + struct.pack(">I", 0)
        self.sock.sendall(header + payload)

    def expect_goaway(self, error: ErrorCodes) -> None:
        """Wait for ATS's GOAWAY and check its error code.

        :param error: The error code the GOAWAY must carry.
        """
        self.pump(lambda: self.terminated is not None, "GOAWAY")
        assert self.terminated == error, f"GOAWAY error {self.terminated}, expected {error!r}"

    def stream_window(self, stream_id: int) -> int:
        """ATS's send window on a stream as the client last made it: credit less bytes received.

        :param stream_id: The stream.
        """
        return self.credit[stream_id] - self.bytes.get(stream_id, 0)

    @property
    def connection_window(self) -> int:
        return self.connection_credit - self.total_received

    def in_flight(self, stream_id: int) -> int:
        """At most this much DATA on the stream has left ATS and not yet arrived.

        :param stream_id: The stream.
        """
        if stream_id in self.ended_streams:
            return 0
        rest = self.length[stream_id] - self.bytes.get(stream_id, 0)
        return max(0, min(self.stream_window(stream_id), self.connection_window, rest))

    @property
    def connection_in_flight(self) -> int:
        return min(max(0, self.connection_window), sum(self.in_flight(s) for s in self.credit))

    @staticmethod
    def _settle(what: str, reopens: bool, does_not: bool) -> bool:
        """Return whether a frame reopens a window, asserting that the DATA in flight cannot change the answer.

        :param what: The frame, named in the assertion.
        :param reopens: Whether the frame reopens a window even if all DATA in flight has arrived.
        :param does_not: Whether the frame reopens none even if no DATA is in flight.
        """
        assert reopens != does_not, f"DATA in flight leaves open whether {what} reopens a window: sync first"
        return reopens

    def update_stream(self, increment: int, stream_id: int = STREAM_ID) -> None:
        """Send a stream WINDOW_UPDATE, counting it if it reopens ATS's window.

        :param increment: The window increment in bytes.
        :param stream_id: The stream to update.
        """
        assert stream_id not in self.ended_streams, f"WINDOW_UPDATE for ended stream {stream_id}"
        window = self.stream_window(stream_id)
        lowest = window - self.in_flight(stream_id)
        connection_lowest = self.connection_window - self.connection_in_flight
        reopens = window <= 0 < window + increment and connection_lowest > 0
        does_not = lowest > 0 or window + increment <= 0 or self.connection_window <= 0
        if self._settle(f"stream {stream_id} WINDOW_UPDATE", reopens, does_not):
            self.reopened["stream_update"] += 1
        elif lowest > 0:
            self.open_updates += 1
        self.credit[stream_id] += increment
        self.conn.increment_flow_control_window(increment, stream_id=stream_id)
        self.flush()

    def update_connection(self, increment: int) -> None:
        """Send a connection WINDOW_UPDATE, counting it if it reopens ATS's window.

        :param increment: The window increment in bytes.
        """
        lowest = self.connection_window - self.connection_in_flight
        if self._settle("connection WINDOW_UPDATE", self.connection_window <= 0, lowest > 0):
            self.reopened["connection_update"] += 1
        else:
            self.open_updates += 1
        self.connection_credit += increment
        self.conn.increment_flow_control_window(increment)
        self.flush()

    def settings(self, *values: int) -> None:
        """Send one SETTINGS frame with each INITIAL_WINDOW_SIZE in turn; it moves each window by the net change.

        :param values: The INITIAL_WINDOW_SIZE values, in frame order; the last applies.
        """
        delta = values[-1] - self.initial_window
        assert delta >= 0 or not any(self.in_flight(s) for s in self.credit), "SETTINGS decrease with DATA in flight"
        reopens, does_not = [], []
        for stream_id in self.credit:
            window = self.stream_window(stream_id)
            if stream_id in self.ended_streams:
                # ATS may not have released the stream yet.
                assert not -delta < window <= 0, f"SETTINGS could reopen ended stream {stream_id}"
            reopens.append(stream_id not in self.ended_streams and -delta < window <= 0)
            does_not.append(window - self.in_flight(stream_id) > 0 or window <= -delta)
        connection_lowest = self.connection_window - self.connection_in_flight
        frame_reopens = delta > 0 and connection_lowest > 0 and any(reopens)
        frame_does_not = delta <= 0 or self.connection_window <= 0 or all(does_not)
        if self._settle("SETTINGS", frame_reopens, frame_does_not):
            self.reopened["settings"] += 1
        for stream_id in self.credit:
            self.credit[stream_id] += delta
        self.initial_window = values[-1]
        self.send_initial_window_settings(*values)

    def drain(self) -> None:
        """Receive all the DATA the windows allow on STREAM_ID, the only open stream, then sync: ATS's windows are exact."""
        target = self.received + self.in_flight(STREAM_ID)
        self.pump(lambda: self.received >= target or self.ended, f"{target} bytes")
        self.sync()
        assert self.received == target, f"received {self.received} bytes, windows allowed {target}"


def scenario_stream(client: Client) -> None:
    """Stream window runs out after one byte; open it BLOCK bytes at a time with stream WINDOW_UPDATEs.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    while not client.ended:
        client.update_stream(BLOCK)
        client.drain()


def scenario_connection(client: Client) -> None:
    """Stream window is unlimited; the connection window runs out and is reopened with connection WINDOW_UPDATEs.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(DEFAULT_WINDOW)
    while not client.ended:
        client.update_connection(DEFAULT_WINDOW)
        client.drain()


def scenario_settings(client: Client) -> None:
    """Stream window runs out after one byte and is opened only by raising SETTINGS_INITIAL_WINDOW_SIZE.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    client.settings(2 * client.length[STREAM_ID])
    client.pump(lambda: client.ended, "the body after a SETTINGS increase")


def scenario_negative(client: Client) -> None:
    """Drive the stream window negative with SETTINGS, raise it but not past 0, back to positive, then reopen it fully.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=BLOCK, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(BLOCK)
    client.settings(0)
    client.sync()
    assert client.received == BLOCK, f"received {client.received} bytes with the stream window negative"
    client.settings(BLOCK // 2)  # window -BLOCK -> -BLOCK/2
    client.sync()
    assert client.received == BLOCK, f"received {client.received} bytes with the stream window negative"
    client.settings(2 * BLOCK)
    # drain() waits for the DATA before the PING: with priority scheduling it can trail the PING ACK.
    client.drain()
    assert client.received == 2 * BLOCK, f"received {client.received} bytes, SETTINGS reopened the window to {BLOCK}"
    client.update_stream(client.length[STREAM_ID])
    client.pump(lambda: client.ended, "the body after a stream WINDOW_UPDATE")


def scenario_negative_update(client: Client) -> None:
    """A stream WINDOW_UPDATE that leaves a negative window <= 0 sends nothing; the next, which reopens it, resumes.

    :param client: The client connected to ATS.
    """
    assert REFRESH < BLOCK, "REFRESH must leave the window negative"
    client.start(initial_window=BLOCK, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(BLOCK)
    client.settings(0)
    client.update_stream(REFRESH)
    client.sync()
    assert client.received == BLOCK, f"received {client.received} bytes with the stream window negative"
    client.update_stream(BLOCK)
    client.drain()
    assert client.received == BLOCK + REFRESH, f"received {client.received} bytes, the window reopened to {REFRESH}"
    client.update_stream(client.length[STREAM_ID])
    client.pump(lambda: client.ended, "the body after a stream WINDOW_UPDATE")


def scenario_shared(client: Client) -> None:
    """Stream 1 stops on its window, stream 3 empties the connection window, and connection WINDOW_UPDATEs resume 1.

    Each stream WINDOW_UPDATE reaches stream 1 while the connection window is empty, so only connection ones re-drive.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=BLOCK)
    client.request()
    client.wait_until_blocked(BLOCK)
    client.request(stream_id=3, path="/small")
    client.wait_until_blocked(BLOCK, stream_id=3)
    client.update_stream(SMALL_LENGTH - BLOCK, stream_id=3)
    client.pump(lambda: 3 in client.ended_streams, "stream 3 to finish")
    assert client.connection_window == 0, f"connection window {client.connection_window} after /small"
    while not client.ended:
        client.update_stream(BLOCK)
        client.sync()
        # Weaker with priority scheduling, where DATA can trail the PING ACK; h2 still rejects DATA over a window.
        assert client.received == client.credit[STREAM_ID] - BLOCK, "stream 1 sent DATA with the connection window empty"
        client.update_connection(BLOCK)
        client.drain()


def scenario_split(client: Client) -> None:
    """Default windows run out together; reopen the connection, then the stream window, with no PING to mask a stall.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=DEFAULT_WINDOW)
    client.request()
    client.wait_until_blocked(DEFAULT_WINDOW)
    client.update_connection(client.length[STREAM_ID])
    client.update_stream(client.length[STREAM_ID])
    client.pump(lambda: client.ended, "the body after connection then stream WINDOW_UPDATE")


def refresh_until_ended(client: Client) -> None:
    """Refresh both windows every REFRESH bytes consumed, as a client acknowledging DATA does.

    :param client: The client connected to ATS.
    """
    acked = 0
    while not client.ended:
        client.pump(lambda acked=acked: client.received - acked >= REFRESH or client.ended, f"{acked + REFRESH} bytes")
        while client.received - acked >= REFRESH and not client.ended:
            client.update_connection(REFRESH)
            client.update_stream(REFRESH)
            acked += REFRESH
    assert acked > 0, "sent no WINDOW_UPDATE"
    client.sync()  # ATS has processed every WINDOW_UPDATE.


def scenario_steady(client: Client) -> None:
    """Refresh both windows every REFRESH bytes consumed, with windows too large to run out.

    :param client: The client connected to ATS.
    """
    body = client.lengths["/body"]
    client.start(initial_window=2 * body, connection_window=2 * body)
    client.request()
    refresh_until_ended(client)


def scenario_slow_reader(client: Client) -> None:
    """Stop reading until ATS's session write buffer is full, then read on with refreshes; WRITE_READY resumes the stream.

    The windows never run out, so no WINDOW_UPDATE re-drives the stream, nor does a SETTINGS raise while it is stalled.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=MAX_WINDOW - 1, connection_window=MAX_WINDOW)
    client.request(path="/large")
    deadline = time.monotonic() + TIMEOUT
    while NOT_WRITE_AVAIL not in client.traffic_out.read_text(errors="replace"):
        assert time.monotonic() < deadline, f"no '{NOT_WRITE_AVAIL}' in traffic.out while the client is not reading"
        time.sleep(0.05)
    client.settings(MAX_WINDOW)  # The open stream window rises by 1.
    refresh_until_ended(client)


def scenario_settings_multi(client: Client) -> None:
    """Repeated INITIAL_WINDOW_SIZE in one frame: a reopen undone in the frame does not re-drive; a repeated one once.

    :param client: The client connected to ATS.
    """
    body = client.lengths["/body"]
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    client.settings(2 * body, 1)  # window 0 -> 2*body-1 -> 0
    client.sync()
    # Weaker with priority scheduling, where DATA can trail the PING ACK; h2 still rejects DATA over a window.
    assert client.received == 1, f"received {client.received} bytes with the stream window 0"
    client.settings(0, 2 * body, 0, 2 * body)  # window 0 -> -1 -> 2*body-1 -> -1 -> 2*body-1
    client.pump(lambda: client.ended, "the body after a multi-value SETTINGS")


def scenario_settings_blocked(client: Client) -> None:
    """SETTINGS reopens the stream window while the connection window is empty; the connection WINDOW_UPDATE resumes it.

    :param client: The client connected to ATS.
    """
    body = client.lengths["/body"]
    client.start(initial_window=DEFAULT_WINDOW)
    client.request()
    client.wait_until_blocked(DEFAULT_WINDOW)
    client.settings(2 * body)
    client.sync()
    # Weaker with priority scheduling, where DATA can trail the PING ACK; h2 still rejects DATA over a window.
    assert client.received == DEFAULT_WINDOW, "stream 1 sent DATA with the connection window empty"
    client.update_connection(body)
    client.pump(lambda: client.ended, "the body after a connection WINDOW_UPDATE")


def scenario_settings_streams(client: Client) -> None:
    """One SETTINGS frame reopens two blocked streams and re-drives once.

    :param client: The client connected to ATS.
    """
    body = client.lengths["/body"]
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    client.request(stream_id=3)
    client.wait_until_blocked(1, stream_id=3)
    client.settings(2 * body)
    client.pump(lambda: {STREAM_ID, 3} <= client.ended_streams, "both bodies after SETTINGS")
    assert client.bytes.get(3, 0) == body, f"stream 3 received {client.bytes.get(3, 0)} of {body} bytes"


def scenario_flapping(client: Client) -> None:
    """Drive the stream, then SETTINGS, then the connection window between <= 0 and > 0, FLAPS times each.

    Each reopening frame goes after drain(), so ATS's windows are exactly the client's. Each WINDOW_UPDATE reopen is
    paired with one for the other window, which that window's limit keeps open whatever DATA is in flight.

    :param client: The client connected to ATS.
    """
    body = client.lengths["/body"]
    client.start(initial_window=1)
    client.request()
    client.wait_until_blocked(1)
    for _ in range(FLAPS):
        client.update_stream(REFRESH)
        client.update_connection(REFRESH)
        client.drain()
    for _ in range(FLAPS):
        client.settings(max(0, client.initial_window - REFRESH))
        client.drain()
        assert client.stream_window(STREAM_ID) < 0, f"stream window {client.stream_window(STREAM_ID)} after a decrease"
        client.settings(client.initial_window - client.stream_window(STREAM_ID) + REFRESH)
        client.drain()
    client.update_stream(body)
    client.drain()
    assert client.connection_window == 0, f"connection window {client.connection_window} after a stream WINDOW_UPDATE"
    for _ in range(FLAPS):
        client.update_connection(REFRESH)
        client.update_stream(REFRESH)
        client.drain()
    client.update_connection(body)
    client.pump(lambda: client.ended, "the body after a connection WINDOW_UPDATE")
    assert client.open_updates == 2 * FLAPS, f"{client.open_updates} WINDOW_UPDATEs to an open window, expected {2 * FLAPS}"


def raise_stream_window_to_max(client: Client) -> None:
    """Stream window 2^31-1 - 65534 behind an empty connection window; SETTINGS 1 -> 65535 then raises it to 2^31-1.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1)
    client.request()
    client.wait_until_blocked(1)
    client.update_stream(MAX_WINDOW)
    client.pump(lambda: client.received >= DEFAULT_WINDOW, "the connection window")
    client.sync()
    assert client.received == DEFAULT_WINDOW, f"received {client.received} bytes, connection window allowed {DEFAULT_WINDOW}"
    client.settings(DEFAULT_WINDOW)  # window exactly MAX_WINDOW
    client.sync()
    assert client.terminated is None, f"GOAWAY error {client.terminated} for a window of exactly {MAX_WINDOW}"


def scenario_boundary(client: Client) -> None:
    """A SETTINGS change that takes a stream window to exactly 2^31-1 is accepted; the stream then completes.

    :param client: The client connected to ATS.
    """
    raise_stream_window_to_max(client)
    client.update_connection(client.length[STREAM_ID])
    client.pump(lambda: client.ended, "the body after a connection WINDOW_UPDATE")


def scenario_overflow_boundary(client: Client) -> None:
    """One more than the boundary: a SETTINGS change that takes a stream window to 2^31 is a FLOW_CONTROL_ERROR.

    :param client: The client connected to ATS.
    """
    raise_stream_window_to_max(client)
    client.send_initial_window_settings(DEFAULT_WINDOW + 1)  # window MAX_WINDOW + 1
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)


def scenario_overflow(client: Client) -> None:
    """A SETTINGS change that pushes a stream window past 2^31-1 must be a FLOW_CONTROL_ERROR (RFC 9113 6.9.2).

    :param client: The client connected to ATS.
    """
    client.start(initial_window=0)
    client.request()
    client.update_stream(MAX_WINDOW)
    client.send_initial_window_settings(MAX_WINDOW)
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)


def scenario_overflow_second(client: Client) -> None:
    """The second INITIAL_WINDOW_SIZE in a frame overflows after the first applies: FLOW_CONTROL_ERROR.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1)
    client.request()
    client.wait_until_blocked(1)
    client.update_stream(MAX_WINDOW)
    client.pump(lambda: client.received >= DEFAULT_WINDOW, "the connection window")
    client.sync()
    assert client.received == DEFAULT_WINDOW, f"received {client.received} bytes, connection window allowed {DEFAULT_WINDOW}"
    client.send_initial_window_settings(2, 1 << 20)
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)


def overflow_one_of_two(client: Client, overflowing_first: bool) -> None:
    """Stream window 0 on one stream, near 2^31-1 on the other; one SETTINGS opens the first and overflows the other.

    The overflowing stream is first or last in ATS's stream list, so the check must cover every stream. The empty
    connection window keeps the near-full stream from sending, and so also the reopened one.

    :param client: The client connected to ATS.
    :param overflowing_first: Whether the overflowing stream is first in ATS's stream list, rather than last.
    """
    reopened, overflowing = (3, 1) if overflowing_first else (1, 3)
    client.start(initial_window=1)
    for stream_id in (1, 3):
        client.request(stream_id=stream_id)
        client.wait_until_blocked(1, stream_id=stream_id)
    client.update_stream(MAX_WINDOW, stream_id=overflowing)
    client.pump(lambda: client.total_received >= DEFAULT_WINDOW, "the connection window")
    client.sync()
    assert client.total_received == DEFAULT_WINDOW, (
        f"received {client.total_received} bytes, connection window allowed {DEFAULT_WINDOW}"
    )
    # ATS's window on the overflowing stream is 1 + MAX_WINDOW - sent, so raising the initial 1 by sent overflows it.
    sent = client.bytes[overflowing]
    client.send_initial_window_settings(1 + sent)
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)
    assert client.bytes[reopened] == 1, f"stream {reopened} received {client.bytes[reopened]} bytes after the GOAWAY"


def scenario_overflow_first_of_two(client: Client) -> None:
    """The overflowing stream is first in ATS's stream list.

    :param client: The client connected to ATS.
    """
    overflow_one_of_two(client, overflowing_first=True)


def scenario_overflow_last_of_two(client: Client) -> None:
    """The overflowing stream is last in ATS's stream list.

    :param client: The client connected to ATS.
    """
    overflow_one_of_two(client, overflowing_first=False)


def scenario_overflow_connection_open(client: Client) -> None:
    """With the connection window open, one SETTINGS frame reopens stream 1, then overflows stream 3: no DATA follows.

    Stream 3's request body is still to come, so ATS has nothing to send on it and its window stays as the client set it.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    headers = [(":method", "POST"), (":scheme", "http"), (":authority", "window.example"), (":path", "/pending")]
    client.conn.send_headers(3, headers + [("content-length", "1")])
    client.credit[3] = client.initial_window
    client.length[3] = 0  # No response before the request body.
    client.update_stream(1, stream_id=3)  # window 2
    client.sync()
    assert 3 not in client.status, f"response {client.status[3]} on stream 3 before its request body"
    client.send_initial_window_settings(2, MAX_WINDOW)  # stream 1: 0 -> 1; stream 3: 2 -> 3, then 2^31
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)
    assert client.received == 1, f"stream 1 received {client.received} bytes before the GOAWAY"


SCENARIOS = {
    "stream": scenario_stream,
    "connection": scenario_connection,
    "settings": scenario_settings,
    "negative": scenario_negative,
    "negative_update": scenario_negative_update,
    "shared": scenario_shared,
    "split": scenario_split,
    "steady": scenario_steady,
    "slow_reader": scenario_slow_reader,
    "settings_multi": scenario_settings_multi,
    "settings_blocked": scenario_settings_blocked,
    "settings_streams": scenario_settings_streams,
    "flapping": scenario_flapping,
    "boundary": scenario_boundary,
    "overflow": scenario_overflow,
    "overflow_second": scenario_overflow_second,
    "overflow_boundary": scenario_overflow_boundary,
    "overflow_first_of_two": scenario_overflow_first_of_two,
    "overflow_last_of_two": scenario_overflow_last_of_two,
    "overflow_connection_open": scenario_overflow_connection_open,
}


def main(port: int, scenario: str, body: int, traffic_out: Path) -> None:
    """Run one scenario against ATS and check the response completed, unless the scenario expects a GOAWAY.

    :param port: The port ATS listens on for HTTP/2 over cleartext.
    :param scenario: The name of the scenario in SCENARIOS.
    :param body: The length of the /body response in bytes.
    :param traffic_out: ATS's traffic.out.
    """
    client = Client(port, body, traffic_out, rcvbuf=SOCKET_BUFFER if scenario == "slow_reader" else 0)
    try:
        SCENARIOS[scenario](client)
    finally:
        client.sock.close()
    if not scenario.startswith("overflow"):
        assert client.ended, "response did not complete"
        length = client.length[STREAM_ID]
        assert client.received == length, f"received {client.received} of {length} bytes"
    for kind, count in client.reopened.items():
        print(f"reopened {kind}={count}")
    print(f"verified scenario={scenario}")


if __name__ == "__main__":
    main(int(sys.argv[1]), sys.argv[2], int(sys.argv[3]), Path(sys.argv[4]))
