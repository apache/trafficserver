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

import socket
import struct
import sys
import time
from collections.abc import Callable

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.errors import ErrorCodes
from h2.events import ConnectionTerminated, DataReceived, Event, PingAckReceived, ResponseReceived, StreamEnded
from h2.settings import SettingCodes
from hyperframe.frame import FRAMES

MAX_WINDOW = 2**31 - 1  # RFC 9113 6.9.1.
DEFAULT_WINDOW = 65535  # RFC 9113 6.9.2: initial connection and stream windows, whatever ATS's receive windows.
FRAME_HEADER = 9  # RFC 9113 4.1.
STREAM_ID = 1
TIMEOUT = 5.0


class Client:
    """A minimal HTTP/2 client that never sends WINDOW_UPDATE unless told to."""

    def __init__(self, port: int) -> None:
        """Connect to ATS on the loopback address.

        :param port: The port ATS listens on for HTTP/2 over cleartext.
        """
        self.conn = H2Connection(config=H2Configuration(client_side=True, header_encoding="utf-8"))
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=TIMEOUT)
        self.status: dict[int, str | None] = {}
        self.bytes: dict[int, int] = {}
        self.ended_streams: set[int] = set()
        self.terminated: int | None = None
        self.pending = b""
        self.ping_acks: set[bytes] = set()
        self.next_ping = 0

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
        self.conn.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: initial_window})
        if connection_window > DEFAULT_WINDOW:
            self.conn.increment_flow_control_window(connection_window - DEFAULT_WINDOW)
        self.flush()
        self.sync()

    def request(self, stream_id: int = STREAM_ID, path: str = "/body") -> None:
        """Send a GET and wait for its 200 response headers.

        :param stream_id: The stream to open.
        :param path: The request path.
        """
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
        """Send one SETTINGS frame with each INITIAL_WINDOW_SIZE in turn; h2 applies only the last.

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


def raise_stream_window_to_max(client: Client) -> None:
    """Stream window 2^31-1 - 65534 behind an empty connection window; SETTINGS 1 -> 65535 then raises it to 2^31-1.

    :param client: The client connected to ATS.
    """
    client.start(initial_window=1)
    client.request()
    client.wait_until_blocked(1)
    client.conn.increment_flow_control_window(MAX_WINDOW, stream_id=STREAM_ID)
    client.flush()
    client.pump(lambda: client.received >= DEFAULT_WINDOW, "the connection window")
    client.sync()
    assert client.received == DEFAULT_WINDOW, f"received {client.received} bytes, connection window allowed {DEFAULT_WINDOW}"
    client.conn.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: DEFAULT_WINDOW})  # window exactly MAX_WINDOW
    client.flush()
    client.sync()
    assert client.terminated is None, f"GOAWAY error {client.terminated} for a window of exactly {MAX_WINDOW}"


def scenario_boundary(client: Client, body: int) -> None:
    """A SETTINGS change that takes a stream window to exactly 2^31-1 is accepted; the stream then completes.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    raise_stream_window_to_max(client)
    client.conn.increment_flow_control_window(body)
    client.flush()
    client.pump(lambda: client.ended, "the body after a connection WINDOW_UPDATE")


def scenario_overflow_boundary(client: Client, body: int) -> None:
    """One more than the boundary: a SETTINGS change that takes a stream window to 2^31 is a FLOW_CONTROL_ERROR.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    raise_stream_window_to_max(client)
    client.send_initial_window_settings(DEFAULT_WINDOW + 1)  # window MAX_WINDOW + 1
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)


def scenario_overflow(client: Client, body: int) -> None:
    """A SETTINGS change that pushes a stream window past 2^31-1 must be a FLOW_CONTROL_ERROR (RFC 9113 6.9.2).

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    client.start(initial_window=0)
    client.request()
    client.conn.increment_flow_control_window(MAX_WINDOW, stream_id=STREAM_ID)
    client.flush()
    client.send_initial_window_settings(MAX_WINDOW)
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)


def scenario_overflow_second(client: Client, body: int) -> None:
    """The second INITIAL_WINDOW_SIZE in a frame overflows after the first applies: FLOW_CONTROL_ERROR.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    client.start(initial_window=1)
    client.request()
    client.wait_until_blocked(1)
    client.conn.increment_flow_control_window(MAX_WINDOW, stream_id=STREAM_ID)
    client.flush()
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
    client.conn.increment_flow_control_window(MAX_WINDOW, stream_id=overflowing)
    client.flush()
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


def scenario_overflow_first_of_two(client: Client, body: int) -> None:
    """The overflowing stream is first in ATS's stream list.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    overflow_one_of_two(client, overflowing_first=True)


def scenario_overflow_last_of_two(client: Client, body: int) -> None:
    """The overflowing stream is last in ATS's stream list.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    overflow_one_of_two(client, overflowing_first=False)


def scenario_overflow_connection_open(client: Client, body: int) -> None:
    """With the connection window open, one SETTINGS frame reopens stream 1, then overflows stream 3: no DATA follows.

    Stream 3's request body is still to come, so ATS has nothing to send on it and its window stays as the client set it.

    :param client: The client connected to ATS.
    :param body: The length of the response body in bytes.
    """
    client.start(initial_window=1, connection_window=MAX_WINDOW)
    client.request()
    client.wait_until_blocked(1)
    headers = [(":method", "POST"), (":scheme", "http"), (":authority", "window.example"), (":path", "/pending")]
    client.conn.send_headers(3, headers + [("content-length", "1")])
    client.conn.increment_flow_control_window(1, stream_id=3)  # window 2
    client.flush()
    client.sync()
    assert 3 not in client.status, f"response {client.status[3]} on stream 3 before its request body"
    client.send_initial_window_settings(2, MAX_WINDOW)  # stream 1: 0 -> 1; stream 3: 2 -> 3, then 2^31
    client.expect_goaway(ErrorCodes.FLOW_CONTROL_ERROR)
    assert client.received == 1, f"stream 1 received {client.received} bytes before the GOAWAY"


SCENARIOS = {
    "boundary": scenario_boundary,
    "overflow": scenario_overflow,
    "overflow_second": scenario_overflow_second,
    "overflow_boundary": scenario_overflow_boundary,
    "overflow_first_of_two": scenario_overflow_first_of_two,
    "overflow_last_of_two": scenario_overflow_last_of_two,
    "overflow_connection_open": scenario_overflow_connection_open,
}


def main(port: int, scenario: str, body: int) -> None:
    """Run one scenario against ATS and check the response completed, unless the scenario expects a GOAWAY.

    :param port: The port ATS listens on for HTTP/2 over cleartext.
    :param scenario: The name of the scenario in SCENARIOS.
    :param body: The length of the response body in bytes.
    """
    client = Client(port)
    try:
        SCENARIOS[scenario](client, body)
    finally:
        client.sock.close()
    if not scenario.startswith("overflow"):
        assert client.ended, "response did not complete"
        assert client.received == body, f"received {client.received} of {body} bytes"
    print(f"verified scenario={scenario}")


if __name__ == "__main__":
    main(int(sys.argv[1]), sys.argv[2], int(sys.argv[3]))
