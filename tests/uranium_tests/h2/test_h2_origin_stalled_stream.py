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
"""How ATS finishes HTTP/2 origin streams that stall, or that end with an empty DATA frame.

A stalled stream must be reset so the origin can free it. A stream that ends with an empty
END_STREAM DATA frame must deliver its whole body, and must be freed without disturbing the
pooled origin connection, whether or not its transaction is still running.

Every client here speaks HTTP/1.1, except the HTTP/2 client in the trailer test, so every other HTTP/2 stream and
stream error is on the origin session. Every HTTP/1.1 response must arrive completely framed.
"""

import re
import socket
import ssl
import sys
import time
from collections.abc import Callable
from pathlib import Path
from typing import BinaryIO

import pytest
from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import ConnectionTerminated, DataReceived, ResponseReceived, StreamEnded, StreamReset, TrailersReceived
from h2.settings import SettingCodes, Settings
from tools.uranium.services import ATS, ATSFactory, ProcessService, ServiceFactory, wait_for_file_lines

from .origin_test_helpers import configure_h2_origin, finish_origin

CANCEL = 8
# A body far larger than the client receive buffer and the ATS send buffer that the slow-client test sets. Three
# of them, 60000 bytes, also fit in the origin connection's initial 65535-byte window.
LARGE_SPLIT_SIZE = 20000


def request(path: str) -> bytes:
    """Return an HTTP/1.1 GET request for path."""
    return f"GET {path} HTTP/1.1\r\nHost: origin.example.com\r\n\r\n".encode()


def read_line(reader: BinaryIO) -> bytes:
    """Read one CRLF-terminated line and return it without the CRLF, and fail if the connection ends first."""
    line = reader.readline(65537)
    assert line.endswith(b"\r\n"), f"the response ended inside a line: {line!r}"
    return line[:-2]


def read_exactly(reader: BinaryIO, size: int) -> bytes:
    """Read exactly size bytes, and fail if the connection ends first."""
    data = reader.read(size)
    assert len(data) == size, f"the response ended {size - len(data)} bytes short"
    return data


def read_response(connection: socket.socket) -> tuple[int, bytes]:
    """Read one HTTP/1.1 response off a socket and return its status and body.

    Fail unless the response is completely framed: a body with a content-length must have exactly
    that many bytes, and a chunked body must end with its last chunk and the CRLF after it. A body
    that ends where the connection closes is refused, since nothing then shows that it is whole,
    and so is any byte that follows the end of the response.
    """
    with connection.makefile("rb") as reader:
        status_line = read_line(reader)
        assert status_line.startswith(b"HTTP/1.1 "), status_line
        status = int(status_line.split(b" ", 2)[1])
        headers: dict[bytes, bytes] = {}
        while line := read_line(reader):
            name, _, value = line.partition(b":")
            headers[name.strip().lower()] = value.strip()
        if headers.get(b"transfer-encoding", b"").lower() == b"chunked":
            body = b""
            while size := int(read_line(reader).split(b";")[0], 16):
                body += read_exactly(reader, size)
                assert read_exactly(reader, 2) == b"\r\n", "a chunk did not end with CRLF"
            # Any trailer fields, then the CRLF that ends the chunked body.
            while read_line(reader):
                pass
        else:
            assert b"content-length" in headers, f"the response has neither a content-length nor chunked framing: {headers}"
            body = read_exactly(reader, int(headers[b"content-length"]))
        connection.settimeout(0.1)
        try:
            extra = reader.peek(1)
        except TimeoutError:
            extra = b""
        assert not extra, f"bytes follow the end of the response: {extra[:80]!r}"
    return status, body


def get(ats: ATS, path: str) -> int:
    """Send one HTTP/1.1 request through ATS and return the response status, once the whole response has arrived."""
    with socket.create_connection(("127.0.0.1", ats.http_port), timeout=30) as connection:
        connection.sendall(request(path))
        status, _ = read_response(connection)
    return status


def get_slowly(ats: ATS, path: str, wait: Callable[[], object] = lambda: time.sleep(1)) -> tuple[int, int]:
    """Send one HTTP/1.1 request through ATS from a client that reads late, and return the status and body length.

    With a small receive buffer and a late read, ATS cannot finish writing a large body to the client before the
    origin ends the stream. The whole response must arrive.

    :param wait: Called after the request is sent; the client reads nothing until it returns.
    """
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as connection:
        connection.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        connection.settimeout(30)
        connection.connect(("127.0.0.1", ats.http_port))
        connection.sendall(request(path))
        wait()
        status, body = read_response(connection)
    return status, len(body)


def get_timed(ats: ATS, path: str) -> tuple[int, bytes, float]:
    """Send one HTTP/1.1 request through ATS and return the status, the body and the seconds it took.

    The whole response must arrive: a body that ATS cuts off fails, even if every body byte came.
    """
    start = time.monotonic()
    with socket.create_connection(("127.0.0.1", ats.http_port), timeout=30) as connection:
        connection.sendall(request(path))
        status, body = read_response(connection)
    return status, body, time.monotonic() - start


def get_h2(ats: ATS, path: str, window: int | None = None, timeout: float = 8) -> tuple[int, bytes, list[tuple[str, str]], float]:
    """Send one HTTP/2 request through ATS and return the status, the body, the trailer fields and the seconds it took.

    Fail unless the stream ends with END_STREAM.

    :param window: The client's initial stream window, if not the default 65535 bytes.
    :param timeout: Seconds to wait for each read from ATS.
    """
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.set_alpn_protocols(["h2"])
    connection = H2Connection(config=H2Configuration(client_side=True, header_encoding="utf-8"))
    if window is not None:
        connection.local_settings = Settings(client=True, initial_values={SettingCodes.INITIAL_WINDOW_SIZE: window})
    status, body, trailers, ended = 0, b"", [], False
    start = time.monotonic()
    with (
        socket.create_connection(("127.0.0.1", ats.https_port), timeout=timeout) as plain,
        context.wrap_socket(plain, server_hostname="origin.example.com") as tls,
    ):
        connection.initiate_connection()
        stream_id = connection.get_next_available_stream_id()
        connection.send_headers(
            stream_id,
            [(":method", "GET"), (":scheme", "https"), (":authority", "origin.example.com"), (":path", path)],
            end_stream=True,
        )
        tls.sendall(connection.data_to_send())
        while not ended:
            data = tls.recv(65536)
            assert data, "ATS closed the connection before the stream ended"
            for event in connection.receive_data(data):
                if isinstance(event, ResponseReceived):
                    status = int(dict(event.headers)[":status"])
                elif isinstance(event, DataReceived):
                    body += event.data
                    connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
                elif isinstance(event, TrailersReceived):
                    trailers = list(event.headers)
                elif isinstance(event, (StreamReset, ConnectionTerminated)):
                    pytest.fail(f"the stream did not end cleanly: {event}")
                elif isinstance(event, StreamEnded):
                    ended = True
            tls.sendall(connection.data_to_send())
    return status, body, trailers, time.monotonic() - start


def metric(ats: ATS, name: str) -> int:
    """Return the current value of one ATS metric."""
    result = ats.traffic_ctl("metric", "get", name)
    assert result.returncode == 0, result.output
    reported, value = result.stdout.split()
    assert reported == name, result.output
    return int(value)


def wait_for_value(read: Callable[[], int], expected: int, what: str, timeout: float = 1.5) -> None:
    """Wait for read() to return a value, and fail with its last value if it does not."""
    deadline = time.monotonic() + timeout
    while (value := read()) != expected and time.monotonic() < deadline:
        time.sleep(0.1)
    assert value == expected, f"{what} is {value}, expected {expected}"


def wait_for_metric(ats: ATS, name: str, expected: int, timeout: float = 1.5) -> None:
    """Wait for a metric to reach a value, and fail with its last value if it does not."""
    wait_for_value(lambda: metric(ats, name), expected, name, timeout)


def start_origin(
    ats_factory: ATSFactory, services: ServiceFactory, plugin: str | None = None, **records: object
) -> tuple[ATS, ProcessService, Path]:
    """Start ATS in front of stalled_stream_origin.py, whose paths stall, trickle or end streams in odd ways.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    :param plugin: A plugin.config line for a test plugin to load, if any.
    :param records: Additional record values for ATS.
    """
    port = services.allocate_port()
    ats = configure_h2_origin(
        ats_factory,
        port,
        disable_log_checks=True,
        **{
            "proxy.config.http.transaction_no_activity_timeout_out": 2,
            # A retry would put the stalled request on the origin a second time.
            "proxy.config.http.connect_attempts_max_retries": 0,
            **records,
        },
    )
    if plugin is not None:
        ats.copy_custom_plugin(f"{{AtsTestPluginsDir}}/{plugin.split()[0]}")
        ats.plugin_config.add_line(plugin)
    stop = ats.run_directory / "stop-origin"
    ssl = Path(__file__).parents[2] / "tools/ssl"
    origin = services.process(
        "origin",
        [
            sys.executable,
            Path(__file__).with_name("stalled_stream_origin.py"),
            str(port),
            ssl / "server.pem",
            ssl / "server.key",
            stop,
            "--large-split-size",
            str(LARGE_SPLIT_SIZE),
        ],
        ready_port=port,
    )
    origin.start()
    ats.start()
    return ats, origin, stop


def assert_clean_origin_session(ats: ATS, origin: ProcessService, paths: list[str], client_streams: int = 0) -> None:
    """Check that every request went over the first origin connection, that every stream was freed, and that no
    stream was reset or failed.

    :param ats: The proxy, still running.
    :param origin: The origin, still running.
    :param paths: Every path the test requested.
    :param client_streams: How many HTTP/2 client streams the test opened, which ATS also frees.
    """
    for path in paths:
        origin.wait_for_output(rf"^conn \d+ request stream=\d+ path={re.escape(path)}$")
    requests = re.findall(r"^conn (\d+) request stream=\d+ path=(\S+)$", origin.output, re.MULTILINE)
    assert requests == [("1", path) for path in paths], requests
    assert "reset stream=" not in origin.output, origin.output
    assert "goaway" not in origin.output, origin.output
    # current_server_streams drops when the transaction lets go of the stream, not when the stream is freed, so
    # also count the streams that were freed.
    wait_for_metric(ats, "proxy.process.http2.current_server_streams", 0)
    wait_for_value(lambda: len(destroyed_streams(ats)), len(paths) + client_streams, "the number of HTTP/2 streams freed")
    assert metric(ats, "proxy.process.http2.stream_errors") == 0


def destroyed_streams(ats: ATS) -> list[str]:
    """Return the http2_stream debug lines for every Http2Stream, origin or client, that ATS has freed so far."""
    traffic = ats.traffic_out.read_text(errors="replace")
    return re.findall(r"\(http2_stream\) .* Destroy stream, ", traffic)


def assert_clean_diags(ats: ATS) -> None:
    """Check that ATS logged no error."""
    diags = ats.diags_log.read_text(errors="replace")
    assert not re.search("ERROR:|FATAL:|Unrecognized configuration value", diags), diags


def test_h2_origin_stalled_stream_is_reset(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Reset a stalled origin stream with CANCEL when its transaction times out, and only that stream.

    The reset is not counted as a stream error. Streams the origin finished, including one whose
    END_STREAM came in its own empty DATA frame, are not reset.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    ats, origin, stop = start_origin(ats_factory, services)

    assert get(ats, "/ok-before") == 200
    assert get(ats, "/split") == 200
    assert get(ats, "/stall") == 504
    output = origin.wait_for_output(r"^conn \d+ request stream=\d+ path=/stall$")
    stalled = re.search(r"^conn (\d+) request stream=(\d+) path=/stall$", output, re.MULTILINE)
    assert stalled is not None
    output = origin.wait_for_output(rf"^conn {stalled[1]} reset stream={stalled[2]} error={CANCEL}$")
    assert get(ats, "/ok-after") == 200

    assert metric(ats, "proxy.process.http2.stream_errors") == 0

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    # Only the stalled stream was cancelled.
    traffic = ats.traffic_out.read_text(errors="replace")
    cancels = re.findall(rf"Send RST_STREAM frame: Error Code: {CANCEL}$", traffic, re.MULTILINE)
    assert len(cancels) == 1, "\n".join(line for line in traffic.splitlines() if "RST_STREAM" in line)
    diags = ats.diags_log.read_text(errors="replace")
    assert not re.search("FATAL:|Unrecognized configuration value", diags), diags


def test_h2_origin_empty_end_stream_reaches_slow_client(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Deliver a whole body that ends with an empty DATA frame to a client that has not read it yet.

    ATS is still writing the body to the client when the origin's END_STREAM arrives, so the end of
    the origin stream must not be taken for the origin giving up.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    ats, origin, stop = start_origin(ats_factory, services, **{"proxy.config.net.sock_send_buffer_size_in": 2048})

    # Three bodies fill most of the origin connection's 65535-byte window, so do not add a fourth.
    paths = [f"/large-split-{attempt}" for attempt in range(3)]
    for path in paths:
        assert get_slowly(ats, path) == (200, LARGE_SPLIT_SIZE)
    assert_clean_origin_session(ats, origin, paths)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


def test_h2_origin_late_empty_end_stream_frees_stream(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Free an origin stream whose empty END_STREAM arrives after the whole response.

    The origin sends the whole response at once but ends each stream half a second later.
    /late-end-empty has no body, so its transaction releases the stream and finishes before the
    END_STREAM arrives, and nothing else is left to free the stream. A stream left behind would
    time out at the keep-alive timeout as an HTTP/2 stream error and take the pooled origin
    connection down with it. An HTTP/2 origin body normally ends only at END_STREAM, so for /late-end-body
    and /late-end-large the transaction is still reading the body from the stream when the
    END_STREAM arrives, and must finish the body from it. For /late-end-large the client also reads
    only after the END_STREAM, so ATS is still writing the body to it then.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    keep_alive_timeout = 2
    ats, origin, stop = start_origin(
        ats_factory,
        services,
        **{
            "proxy.config.http.keep_alive_no_activity_timeout_out": keep_alive_timeout,
            "proxy.config.net.sock_send_buffer_size_in": 2048,
        },
    )

    paths = ["/late-end-empty", "/late-end-body"]
    for path in paths:
        assert get(ats, path) == 200
        origin.wait_for_output(rf"^conn \d+ ended stream=\d+ path={re.escape(path)}$")
        wait_for_metric(ats, "proxy.process.http2.current_server_streams", 0)
    paths.append("/late-end-large")
    ended = r"^conn \d+ ended stream=\d+ path=/late-end-large$"
    assert get_slowly(ats, "/late-end-large", lambda: origin.wait_for_output(ended)) == (200, LARGE_SPLIT_SIZE)
    wait_for_metric(ats, "proxy.process.http2.current_server_streams", 0)

    # A leaked stream would have timed out by now.
    time.sleep(keep_alive_timeout + 1)
    paths.append("/ok-after")
    assert get(ats, "/ok-after") == 200
    assert_clean_origin_session(ats, origin, paths)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


def test_h2_origin_late_empty_end_stream_after_buffered_body(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Keep a late empty END_STREAM away from a transaction that has already read the whole body.

    The hold_txn_mutex plugin holds the transaction's mutex on a task thread while the origin's
    response header and whole body arrive. The header's read event misses its try-lock and is
    retried, so the body is counted on the stream's read VIO first. When the retry runs, HttpSM
    finds the whole body already buffered, ends the server side of the tunnel at once with
    HTTP_TUNNEL_EVENT_PRECOMPLETE and releases the stream, which waits for END_STREAM. The client
    reads only after the END_STREAM arrives, so the transaction is still writing the body to it
    then. The READ_COMPLETE for that END_STREAM must not reach the transaction, which has stopped
    handling events for the stream: its tunnel handler takes it for the end of the tunnel, cuts
    the client off, and fails an assertion in a debug build.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    ats, origin, stop = start_origin(
        ats_factory,
        services,
        plugin="hold_txn_mutex.so held-late-end 20 500",
        **{
            "proxy.config.net.sock_send_buffer_size_in": 2048,
            "proxy.config.diags.debug.tags": "http|http2|hold_txn_mutex",
        },
    )

    # The first request opens the origin connection and settles its SETTINGS.
    paths = ["/ok-before", "/held-late-end"]
    assert get(ats, "/ok-before") == 200
    ended = r"^conn \d+ ended stream=\d+ path=/held-late-end$"
    assert get_slowly(ats, "/held-late-end", lambda: origin.wait_for_output(ended)) == (200, LARGE_SPLIT_SIZE)

    # Check that the test reached the window it is for: the server side of the tunnel was done
    # before the tunnel started, so the stream was released while it waited for END_STREAM.
    traffic = ats.traffic_out.read_text(errors="replace")
    held = re.search(r"\(hold_txn_mutex\) \[(\d+)\] holding the transaction mutex", traffic)
    assert held is not None, "the plugin never held the transaction mutex"
    assert re.search(rf"\(http_tunnel\) \[{held[1]}\] \[tunnel_run\] producer already done", traffic), (
        "the body was not all buffered before the tunnel started"
    )
    assert "[tunnel_handler, VC_EVENT_READ_COMPLETE" not in traffic
    # release() disabled the read VIO, so the stream held the READ_COMPLETE for END_STREAM.
    assert "defer VC_EVENT_READ_COMPLETE until the read VIO is re-enabled" in traffic

    paths.append("/ok-after")
    assert get(ats, "/ok-after") == 200
    assert_clean_origin_session(ats, origin, paths)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


def test_h2_origin_end_stream_without_length_while_header_waits(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Finish a response with no content-length whose END_STREAM arrives while its header waits to be read.

    The hold_txn_mutex plugin holds the transaction's mutex on a task thread while the origin sends a
    response header with no content-length, the whole body and an empty END_STREAM DATA frame. The
    header's read event misses its try-lock and is retried, and the READ_COMPLETE for END_STREAM
    takes its place, so the transaction reads the header knowing the origin has ended the stream.
    No more frames will come for the stream, so the transaction must take the buffered body as the
    whole body and not wait for more until the inactivity timeout cuts the client off.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    inactivity_timeout = 2
    ats, origin, stop = start_origin(
        ats_factory,
        services,
        plugin="hold_txn_mutex.so held-late-end 20 500",
        **{
            "proxy.config.http.transaction_no_activity_timeout_out": inactivity_timeout,
            "proxy.config.diags.debug.tags": "http|http2|hold_txn_mutex",
        },
    )

    # The first request opens the origin connection and settles its SETTINGS.
    paths = ["/ok-before", "/held-late-end-nocl"]
    assert get(ats, "/ok-before") == 200
    status, body, seconds = get_timed(ats, "/held-late-end-nocl")
    assert (status, body) == (200, b"x" * LARGE_SPLIT_SIZE)
    assert seconds < inactivity_timeout - 0.5, f"the response took {seconds:.2f} s"

    # Check that the test reached the window it is for: the header was read on the READ_COMPLETE.
    traffic = ats.traffic_out.read_text(errors="replace")
    held = re.search(r"\(hold_txn_mutex\) \[(\d+)\] holding the transaction mutex", traffic)
    assert held is not None, "the plugin never held the transaction mutex"
    assert re.search(rf"\(http\) \[{held[1]}\] \[state_read_server_response_header, VC_EVENT_READ_COMPLETE", traffic), (
        "the response header was not read on the READ_COMPLETE for END_STREAM"
    )

    paths.append("/ok-after")
    assert get(ats, "/ok-after") == 200
    assert_clean_origin_session(ats, origin, paths)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


def test_h2_origin_end_stream_without_length_while_hook_waits(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Finish a response with no content-length whose END_STREAM arrives while a plugin holds the header hook.

    The origin sends a response header with no content-length at once, and the whole body and an
    empty END_STREAM DATA frame while the hold_txn_mutex plugin keeps the transaction at the read
    response header hook. The transaction reads nothing from the stream there, so the stream drops
    the READ_COMPLETE for END_STREAM. When the hook is done, the body is already buffered and no
    more frames will come, so the transaction must take the buffered body as the whole body.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    inactivity_timeout = 2
    ats, origin, stop = start_origin(
        ats_factory,
        services,
        plugin="hold_txn_mutex.so held-body-nocl 0 500 read-response",
        **{
            "proxy.config.http.transaction_no_activity_timeout_out": inactivity_timeout,
            "proxy.config.diags.debug.tags": "http|http2|hold_txn_mutex",
        },
    )

    paths = ["/ok-before", "/held-body-nocl"]
    assert get(ats, "/ok-before") == 200
    status, body, seconds = get_timed(ats, "/held-body-nocl")
    assert (status, body) == (200, b"x" * LARGE_SPLIT_SIZE)
    assert seconds < inactivity_timeout - 0.5, f"the response took {seconds:.2f} s"

    # Check that the test reached the window it is for: END_STREAM arrived during the hold.
    origin.wait_for_output(r"^conn \d+ ended stream=\d+ path=/held-body-nocl$")
    traffic = ats.traffic_out.read_text(errors="replace")
    held = re.search(r"\(hold_txn_mutex\) \[(\d+)\] holding the transaction mutex", traffic)
    assert held is not None, "the plugin never held the transaction mutex"
    released = traffic.index(f"[{held[1]}] releasing the transaction mutex", held.end())
    assert "Received DATA frame" in traffic[held.end() : released], "the body did not arrive while the plugin held the transaction"

    paths.append("/ok-after")
    assert get(ats, "/ok-after") == 200
    assert_clean_origin_session(ats, origin, paths)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


def test_h2_origin_end_stream_before_header_fails_at_once(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Fail a response at once when the origin ends the stream with an empty DATA frame and no header.

    No header will come for the stream, so the transaction must not wait for the inactivity
    timeout.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    """
    inactivity_timeout = 2
    ats, origin, stop = start_origin(
        ats_factory, services, **{"proxy.config.http.transaction_no_activity_timeout_out": inactivity_timeout}
    )

    assert get(ats, "/ok-before") == 200
    status, _, seconds = get_timed(ats, "/end-no-header")
    assert status == 502
    assert seconds < inactivity_timeout - 0.5, f"the response took {seconds:.2f} s"
    origin.wait_for_output(r"^conn \d+ ended stream=\d+ path=/end-no-header$")
    assert get(ats, "/ok-after") == 200
    assert metric(ats, "proxy.process.http2.stream_errors") == 0
    # ATS writes error.log entries from a buffer a second or two after logging them, and shutdown does not wait for
    # that write, so the line has to be on disk before ATS stops.
    wait_for_file_lines(ats.error_log, re.escape("Server closed connection while reading response header."), 1)

    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)


@pytest.mark.parametrize("client", ["http/1.1", "h2", "h2-small-window"])
@pytest.mark.parametrize("path", ["/held-trailer", "/held-trailer-cl", "/trailer"])
def test_h2_origin_trailer_after_body(ats_factory: ATSFactory, services: ServiceFactory, path: str, client: str) -> None:
    """Keep an origin trailer out of the body, and pass it on to an HTTP/2 client as a trailer.

    The origin sends a response header, the whole body without END_STREAM and a trailing HEADERS
    frame that ends the stream. For /held-trailer and /held-trailer-cl the body and the trailer
    arrive while the hold_txn_mutex plugin keeps the transaction at the read response header hook,
    so the trailer has already ended the stream, after the body in the same buffer, when the body
    tunnel starts. /held-trailer has no content-length and /held-trailer-cl has one. /trailer is
    /held-trailer with no hold. An HTTP/2 client must get the whole body and then the trailer as
    trailing HEADERS. The small-window client lets ATS send only part of the body before the
    origin's side of the tunnel is done, so the rest of the body must still go out as DATA. An
    HTTP/1.1 client must not get the trailer in its body, since ATS does not pass an HTTP/2
    trailer on to HTTP/1.1. Every response must finish well before the inactivity timeout.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Runs the origin.
    :param path: The origin path, which picks the response.
    :param client: The protocol the client speaks to ATS, and for HTTP/2 its window.
    """
    inactivity_timeout = 2
    ats, origin, stop = start_origin(
        ats_factory,
        services,
        plugin="hold_txn_mutex.so held-trailer 0 500 read-response",
        **{
            "proxy.config.http.transaction_no_activity_timeout_out": inactivity_timeout,
            "proxy.config.diags.debug.tags": "http|http2|hold_txn_mutex",
            # The small-window client opens its window at most 1024 bytes at a time, below the
            # 2560-byte default here, so ATS would otherwise reset it as a window update flood.
            "proxy.config.http2.min_avg_window_update": 0,
        },
    )

    paths = ["/ok-before", path, "/ok-after"]
    assert get(ats, "/ok-before") == 200
    if client.startswith("h2"):
        window = 1024 if client == "h2-small-window" else None
        status, body, trailers, seconds = get_h2(ats, path, window)
        assert trailers == [("x-origin-trailer", "origin-trailer-value")]
    else:
        status, body, seconds = get_timed(ats, path)
    assert status == 200
    assert body == b"x" * LARGE_SPLIT_SIZE, f"{len(body)} bytes ending {body[-80:]!r}"
    assert seconds < inactivity_timeout - 0.5, f"the response took {seconds:.2f} s"

    if path.startswith("/held"):
        # Check that the test reached the window it is for: the body and the trailer arrived while
        # the transaction waited at the hook.
        origin.wait_for_output(rf"^conn \d+ ended stream=\d+ path={path}$")
        traffic = ats.traffic_out.read_text(errors="replace")
        held = re.search(r"\(hold_txn_mutex\) \[(\d+)\] will hold the transaction mutex", traffic)
        assert held is not None, "the plugin never held the transaction"
        released = traffic.find(f"[{held[1]}] releasing the transaction mutex", held.end())
        assert released >= 0, "the plugin never released the transaction"
        window_text = traffic[held.end() : released]
        assert "Received DATA frame" in window_text, "the body did not arrive while the plugin held the transaction"
        assert re.search(r"\(http2_stream\) .*trailing header: Skipping send_headers initialization", window_text), (
            "the trailer did not arrive while the plugin held the transaction"
        )

    assert get(ats, "/ok-after") == 200
    assert_clean_origin_session(ats, origin, paths, client_streams=1 if client.startswith("h2") else 0)
    finish_origin(services, origin, stop)
    ats.stop()
    assert "Traceback" not in origin.output, origin.output
    assert_clean_diags(ats)
