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
"""A slow client that fills the cache must not slow down the origin or the read-while-writer readers."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import http.client
import json
from pathlib import Path
import socket
import ssl
import struct
import sys
import time
from typing import Any, Mapping
from urllib.parse import quote, urlsplit

import h2.config
import h2.connection
import h2.events
import pytest

from tools.uranium.services import ATS, ATSFactory, ServiceFactory
from uranium_tests.cache.rww_fill_origin import body_bytes

TEST_DIRECTORY = Path(__file__).parent
FRAGMENT_SIZE = 64 * 1024
LARGE_SIZE = 8 * 1024 * 1024  # Larger than the loopback socket buffers, so a client that stops reading holds back ATS.
MEDIUM_SIZE = 1024 * 1024
ORIGIN_FINISH_SECONDS = 5  # The origin sends LARGE_SIZE at full speed well within this.
FILL_STARTED = "rww fill: started"
WAITING_DETACHED = "rww fill: client left before its reader opened"
READER_OPEN = "rww fill: reader open"
CLIENT_RECEIVE_BUFFER = 64 * 1024


@dataclass
class Response:
    """What a client received."""

    status: int
    headers: dict[str, str]
    body: bytes
    first_body_time: float = 0.0  # Wall-clock time of the first body byte, 0 if there was none.


@dataclass
class Proxy:
    """An ATS in front of the paced origin."""

    ats: ATS
    origin_log: Path

    def events(self, target: str, event: str) -> list[dict[str, Any]]:
        """Return the origin's events of one kind for one request target.

        :param target: Request path and query as the origin saw it.
        :param event: ``request``, ``done`` or ``cut``.
        """
        if not self.origin_log.exists():
            return []
        text = self.origin_log.read_text(encoding="utf-8")
        # The origin may be part way through appending the last line.
        lines = text.split("\n")[:-1]
        records = [json.loads(line) for line in lines if line]
        return [r for r in records if r["path"] == target and r["event"] == event]

    def wait_event(self, target: str, event: str, timeout: float) -> dict[str, Any] | None:
        """Wait for the origin's first event of one kind for one target.

        :param target: Request path and query as the origin saw it.
        :param event: ``request``, ``done`` or ``cut``.
        :param timeout: Seconds to wait.
        """
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            found = self.events(target, event)
            if found:
                return found[0]
            time.sleep(0.05)
        return None

    def log_codes(self, target: str, count: int, timeout: float = 10) -> list[str]:
        """Wait for the access log to show a number of transactions for a target, and return their result codes.

        :param target: Request target; only its path is matched.
        :param count: Number of transactions to wait for.
        :param timeout: Seconds to wait for them.
        """
        log = self.ats.log_directory / "rww.log"
        path = urlsplit(target).path
        deadline = time.monotonic() + timeout
        codes: list[str] = []
        while time.monotonic() < deadline:
            if log.exists():
                lines = log.read_text(encoding="utf-8").splitlines()
                codes = [line.split()[-1] for line in lines if urlsplit(line.split()[0]).path == path]
                if len(codes) >= count:
                    break
            time.sleep(0.1)
        return codes

    def debug_log(self) -> str:
        """Return what ATS has written to its debug output so far."""
        text = ""
        for path in (self.ats.traffic_out, self.ats.diags_log):
            if path.exists():
                text += path.read_text(encoding="utf-8", errors="replace")
        return text

    def fill_count(self) -> int:
        """Return how many transactions started a read-while-writer fill, from the debug log."""
        return self.debug_log().count(FILL_STARTED)


def start_proxy(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    *,
    is_fill_enabled: bool = True,
    enable_tls: bool = False,
    remap_options: str = "",
    records: Mapping[str, object] | None = None,
    config_files: Mapping[str, str] | None = None,
    plugins: tuple[str, ...] = (),
    remap_target: str | None = None,
    prefix_rules: Mapping[str, str] | None = None,
) -> Proxy:
    """Start the paced origin and an ATS that caches it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param is_fill_enabled: Value of ``proxy.config.http.cache.read_while_writer_fill``.
    :param enable_tls: Whether ATS also listens for TLS and HTTP/2.
    :param remap_options: Text appended to the remap rule, such as a plugin.
    :param records: Extra records.
    :param config_files: Extra configuration files, by name.
    :param plugins: Test plugins from ``plugins/`` to load, by file name.
    :param remap_target: Origin URL to map to instead of the paced origin.
    :param prefix_rules: Remap options by path prefix. Each prefix maps to the root of the same target, ahead of the
        catch-all rule, so its requests share the catch-all's cache keys under other settings.
    """
    origin_port = services.allocate_port()
    origin_log = ats_factory.run_directory / f"origin-{origin_port}.jsonl"
    origin = services.process(
        "origin",
        (sys.executable, TEST_DIRECTORY / "rww_fill_origin.py", str(origin_port), "--log", str(origin_log)),
        ready_port=origin_port,
    )
    ats = ats_factory.create("ts", enable_tls=enable_tls, enable_cache=True)
    ats.records.update(
        {
            "proxy.config.http.cache.read_while_writer_fill": int(is_fill_enabled),
            "proxy.config.cache.enable_read_while_writer": 1,
            "proxy.config.cache.target_fragment_size": FRAGMENT_SIZE,
            "proxy.config.http.background_fill_completed_threshold": "0.0",
            "proxy.config.http.cache.required_headers": 0,
            "proxy.config.http.cache.max_open_read_retries": 10,
            "proxy.config.http.cache.open_read_retry_time": 50,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_rww_fill|rww_fill_response_sink",
            "proxy.config.log.max_secs_per_buffer": 1,
            **(records or {}),
        }
    )
    if enable_tls:
        ats.add_default_ssl_files()
        ats.ssl_multicert_config.add_lines(
            """
ssl_multicert:
  - dest_ip: "*"
    ssl_cert_name: server.pem
    ssl_key_name: server.key
"""
        )
        ats.records.update(
            {
                "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
                "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            }
        )
    ats.plugin_config.add_line("xdebug.so --enable=x-cache")
    for plugin in plugins:
        ats.copy_custom_plugin(f"plugins/.libs/{plugin}")
        ats.plugin_config.add_line(plugin)
    ats.set_logging_yaml(
        {
            "logging": {
                "formats": [{"name": "rww", "format": "%<cquc> %<crc>"}],
                "logs": [{"filename": "rww", "format": "rww", "mode": "ascii"}],
            }
        }
    )
    if remap_target is None:
        remap_target = f"http://127.0.0.1:{origin_port}/"
    for prefix, options in (prefix_rules or {}).items():
        ats.remap_config.add_line(f"map {prefix} {remap_target} {options}")
    ats.remap_config.add_line(f"map / {remap_target} {remap_options}")
    for name, content in (config_files or {}).items():
        ats.write_config_file(name, content)
    origin.start()
    ats.start()
    return Proxy(ats, origin_log)


def read_response(sock: socket.socket | ssl.SSLSocket, timeout: float, data: bytes = b"") -> Response:
    """Read an HTTP/1.x response that ends when the connection closes.

    :param sock: Connected socket the request was sent on.
    :param timeout: Seconds to wait for the whole response.
    :param data: Bytes of the response already read from the socket.
    """
    sock.settimeout(timeout)
    first_body_time = 0.0
    while True:
        chunk = sock.recv(256 * 1024)
        if not chunk:
            break
        data += chunk
        if not first_body_time and b"\r\n\r\n" in data and len(data) > data.index(b"\r\n\r\n") + 4:
            first_body_time = time.time()
    head, _, raw_body = data.partition(b"\r\n\r\n")
    lines = head.decode().split("\r\n")
    status = int(lines[0].split(" ")[1])
    headers = {k.strip().lower(): v.strip() for k, v in (line.split(":", 1) for line in lines[1:] if ":" in line)}
    body = raw_body
    if headers.get("transfer-encoding") == "chunked":
        body = dechunk(raw_body)
    return Response(status, headers, body, first_body_time)


def dechunk(raw: bytes) -> bytes:
    """Return the payload of a chunked body.

    :param raw: The chunked body as sent on the wire.
    """
    body = b""
    while raw:
        size_line, _, raw = raw.partition(b"\r\n")
        size = int(size_line.split(b";")[0], 16)
        if size == 0:
            break
        body += raw[:size]
        raw = raw[size + 2 :]
    return body


@dataclass
class StalledClient:
    """An HTTP/1.x client that sends its request and does not read until resumed."""

    port: int
    target: str
    http_version: str = "1.1"
    headers: Mapping[str, str] = field(default_factory=dict)
    sock: socket.socket = field(init=False)
    received: bytes = field(init=False, default=b"")

    def __post_init__(self) -> None:
        """Connect with a small receive buffer and send the request."""
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, CLIENT_RECEIVE_BUFFER)
        self.sock.connect(("127.0.0.1", self.port))
        extra = "".join(f"{k}: {v}\r\n" for k, v in self.headers.items())
        request = f"GET {self.target} HTTP/{self.http_version}\r\nHost: 127.0.0.1\r\nConnection: close\r\n{extra}\r\n"
        self.sock.sendall(request.encode())

    def resume(self, timeout: float = 60) -> Response:
        """Read the whole response.

        :param timeout: Seconds to wait for it.
        """
        try:
            return read_response(self.sock, timeout, self.received)
        finally:
            self.sock.close()

    def read_some(self, body_bytes: int, timeout: float = 30) -> None:
        """Read until at least some of the body has arrived.

        :param body_bytes: Body bytes to wait for.
        :param timeout: Seconds to wait for them.
        """
        self.sock.settimeout(timeout)
        data = self.received
        while b"\r\n\r\n" not in data or len(data) - data.index(b"\r\n\r\n") - 4 < body_bytes:
            chunk = self.sock.recv(64 * 1024)
            assert chunk, "the connection closed before the body arrived"
            data += chunk
        self.received = data

    def leave(self, is_reset: bool) -> None:
        """Close the connection without reading the rest.

        :param is_reset: Whether to reset the connection instead of closing it.
        """
        close_socket(self.sock, is_reset)


@dataclass
class H2StalledClient:
    """An HTTP/2 client that sends its request and does not read until resumed."""

    port: int
    target: str
    sock: ssl.SSLSocket = field(init=False)
    connection: h2.connection.H2Connection = field(init=False)

    def __post_init__(self) -> None:
        """Connect over TLS with ALPN h2 and send the request."""
        context = ssl.create_default_context()
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        context.set_alpn_protocols(["h2"])
        raw = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, CLIENT_RECEIVE_BUFFER)
        raw.connect(("127.0.0.1", self.port))
        self.sock = context.wrap_socket(raw, server_hostname="localhost")
        assert self.sock.selected_alpn_protocol() == "h2"
        self.connection = h2.connection.H2Connection(config=h2.config.H2Configuration(client_side=True))
        self.connection.initiate_connection()
        headers = [(":method", "GET"), (":path", self.target), (":authority", "127.0.0.1"), (":scheme", "https")]
        self.connection.send_headers(1, headers, end_stream=True)
        self.sock.sendall(self.connection.data_to_send())

    def resume(self, timeout: float = 60) -> Response:
        """Read the whole response on stream 1.

        :param timeout: Seconds to wait for it.
        """
        self.sock.settimeout(timeout)
        status = 0
        headers: dict[str, str] = {}
        body = b""
        first_body_time = 0.0
        try:
            while True:
                data = self.sock.recv(256 * 1024)
                if not data:
                    break
                for event in self.connection.receive_data(data):
                    if isinstance(event, h2.events.ResponseReceived):
                        headers = {k.decode().lower(): v.decode() for k, v in event.headers}
                        status = int(headers[":status"])
                    elif isinstance(event, h2.events.DataReceived):
                        if not first_body_time:
                            first_body_time = time.time()
                        body += event.data
                        self.connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
                    elif isinstance(event, (h2.events.StreamEnded, h2.events.StreamReset)):
                        return Response(status, headers, body, first_body_time)
                self.sock.sendall(self.connection.data_to_send())
        finally:
            self.sock.close()
        return Response(status, headers, body, first_body_time)

    def read_some(self, body_bytes: int, timeout: float = 30) -> None:
        """Read until at least some of the body has arrived.

        :param body_bytes: Body bytes to wait for.
        :param timeout: Seconds to wait for them.
        """
        self.sock.settimeout(timeout)
        received = 0
        while received < body_bytes:
            data = self.sock.recv(64 * 1024)
            assert data, "the connection closed before the body arrived"
            for event in self.connection.receive_data(data):
                if isinstance(event, h2.events.DataReceived):
                    received += len(event.data)
                    self.connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
            self.sock.sendall(self.connection.data_to_send())

    def leave(self, is_reset: bool) -> None:
        """Close the connection without reading the rest.

        :param is_reset: Whether to reset the TCP connection instead of closing it.
        """
        close_socket(self.sock, is_reset)


def close_socket(sock: socket.socket, is_reset: bool) -> None:
    """Close a client socket with a FIN, or with an RST.

    :param sock: The socket to close.
    :param is_reset: Whether to send an RST, by closing with a zero linger time.
    """
    if is_reset:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    sock.close()


def stalled_client(proxy: Proxy, target: str, protocol: str) -> StalledClient | H2StalledClient:
    """Open a client of the given protocol that does not read until resumed.

    :param proxy: The ATS to send the request to.
    :param target: Request path and query.
    :param protocol: ``h1`` or ``h2``.
    """
    if protocol == "h2":
        return H2StalledClient(proxy.ats.https_port, target)
    return StalledClient(proxy.ats.http_port, target)


def fetch(proxy: Proxy, target: str, headers: Mapping[str, str] | None = None, timeout: float = 30) -> Response:
    """Read a whole response at full speed over HTTP/1.1.

    :param proxy: The ATS to send the request to.
    :param target: Request path and query.
    :param headers: Extra request headers.
    :param timeout: Seconds to wait for the response.
    """
    connection = http.client.HTTPConnection("127.0.0.1", proxy.ats.http_port, timeout=timeout)
    try:
        connection.request("GET", target, headers=dict(headers or {}))
        response = connection.getresponse()
        body = response.read()
        return Response(response.status, {k.lower(): v for k, v in response.getheaders()}, body)
    finally:
        connection.close()


def fetch_cached(proxy: Proxy, target: str) -> Response:
    """Read a response and report its cache status in the ``x-cache`` header.

    :param proxy: The ATS to send the request to.
    :param target: Request path and query.
    """
    return fetch(proxy, target, {"X-Debug": "x-cache"})


@pytest.mark.parametrize("protocol", ["h1", "h2"])
def test_slow_ua1_does_not_stall_origin(ats_factory: ATSFactory, services: ServiceFactory, protocol: str) -> None:
    """The origin and a read-while-writer reader finish while the filling client reads nothing.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param protocol: Protocol of the slow client.
    """
    proxy = start_proxy(ats_factory, services, enable_tls=protocol == "h2")
    target = f"/slow-ua1?size={LARGE_SIZE}&p={protocol}"
    ua1 = stalled_client(proxy, target, protocol)
    assert proxy.wait_event(target, "request", 5) is not None

    ua2 = fetch(proxy, target)
    done = proxy.wait_event(target, "done", ORIGIN_FINISH_SECONDS)
    ua1_response = ua1.resume()

    assert done is not None, "the origin did not finish while the filling client was stalled"
    assert ua2.status == 200
    assert ua2.body == body_bytes(target, LARGE_SIZE)
    assert ua1_response.status == 200
    assert ua1_response.body == body_bytes(target, LARGE_SIZE)
    assert len(proxy.events(target, "request")) == 1
    assert proxy.fill_count() == 1


def test_slow_ua1_stalls_origin_when_disabled(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Without the setting, the stalled client holds back the origin, which is what the fill mode removes.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services, is_fill_enabled=False)
    target = f"/disabled?size={LARGE_SIZE}"
    ua1 = StalledClient(proxy.ats.http_port, target)
    assert proxy.wait_event(target, "request", 5) is not None

    done = proxy.wait_event(target, "done", ORIGIN_FINISH_SECONDS)
    ua1_response = ua1.resume()

    assert done is None
    assert ua1_response.body == body_bytes(target, LARGE_SIZE)
    assert proxy.fill_count() == 0


def test_ua1_starts_before_fill_completes(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """The filling client gets its first body bytes from the first fragment, not when the fill ends.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    size = 4 * MEDIUM_SIZE
    target = f"/paced?size={size}&rate={MEDIUM_SIZE}"
    response = StalledClient(proxy.ats.http_port, target).resume()
    done = proxy.wait_event(target, "done", 10)

    assert done is not None
    assert response.body == body_bytes(target, size)
    assert response.first_body_time < done["t"] - 1.0
    assert proxy.fill_count() == 1


def test_small_cl_is_not_filled(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A body that fits in the tunnel buffer takes the usual path.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    target = "/tiny?size=16384"
    response = fetch(proxy, target)

    assert response.body == body_bytes(target, 16384)
    assert proxy.fill_count() == 0


def test_object_smaller_than_fragment(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """When the writer closes before the reader attaches, the client still gets the whole object.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    size = 48 * 1024
    responses = [(f"/small?size={size}&n={n}", fetch(proxy, f"/small?size={size}&n={n}")) for n in range(20)]

    for target, response in responses:
        assert response.status == 200, target
        assert response.body == body_bytes(target, size), target
    assert proxy.fill_count() == 20


def test_vary_mismatch(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """The filling client reads its own object even when the origin request differs on the Vary header.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        remap_options="@plugin=header_rewrite.so @pparam=rww_fill_vary.conf",
        config_files={"rww_fill_vary.conf": "cond %{SEND_REQUEST_HDR_HOOK}\n  set-header X-Test b\n"},
    )
    target = f"/vary?size={MEDIUM_SIZE}&vary=1"
    response = fetch(proxy, target, {"X-Test": "a"})

    assert response.status == 200
    assert response.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == 1


@pytest.mark.parametrize("http_version", ["1.1", "1.0"])
def test_small_chunked_origin(ats_factory: ATSFactory, services: ServiceFactory, http_version: str) -> None:
    """A chunked body that ends before the client's reader opens reaches the client whole.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param http_version: HTTP version of the filling client.
    """
    proxy = start_proxy(ats_factory, services)
    size = 48 * 1024
    target = f"/small-chunked?size={size}&chunked=1&v={http_version}"
    response = StalledClient(proxy.ats.http_port, target, http_version).resume(timeout=15)

    assert response.status == 200
    assert response.body == body_bytes(target, size)
    assert proxy.fill_count() == 1


@pytest.mark.parametrize("http_version", ["1.1", "1.0"])
def test_chunked_origin(ats_factory: ATSFactory, services: ServiceFactory, http_version: str) -> None:
    """A chunked origin body reaches the client whole and is cached as the origin sent it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param http_version: HTTP version of the filling client.
    """
    proxy = start_proxy(ats_factory, services)
    target = f"/chunked?size={MEDIUM_SIZE}&chunked=1&v={http_version}"
    response = StalledClient(proxy.ats.http_port, target, http_version).resume()
    cached = fetch_cached(proxy, target)

    assert response.status == 200
    assert response.body == body_bytes(target, MEDIUM_SIZE)
    if http_version == "1.1":
        assert response.headers.get("transfer-encoding") == "chunked"
    else:
        assert "transfer-encoding" not in response.headers
    assert "hit" in cached.headers.get("x-cache", "")
    assert cached.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == 1


def test_100_continue_origin(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """An interim 100 response from the origin does not end up in the cached body.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    target = f"/continue?size={MEDIUM_SIZE}&continue=1"
    response = fetch(proxy, target)
    cached = fetch_cached(proxy, target)

    assert response.body == body_bytes(target, MEDIUM_SIZE)
    assert "hit" in cached.headers.get("x-cache", "")
    assert cached.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == 1


def test_replace(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A stale object that the origin replaces is filled and served as the new body.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    target = f"/replace?size={MEDIUM_SIZE}&replace=1"
    first = fetch(proxy, target)
    time.sleep(2)
    second = fetch(proxy, target)
    cached = fetch_cached(proxy, target)

    assert first.body == body_bytes(target, MEDIUM_SIZE, 1)
    assert second.body == body_bytes(target, MEDIUM_SIZE, 2)
    assert "hit" in cached.headers.get("x-cache", "")
    assert cached.body == body_bytes(target, MEDIUM_SIZE, 2)
    assert proxy.fill_count() == 2


def test_many_rww_readers(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Several read-while-writer readers all finish while the filling client reads nothing.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    target = f"/many?size={LARGE_SIZE}"
    ua1 = StalledClient(proxy.ats.http_port, target)
    assert proxy.wait_event(target, "request", 5) is not None

    with ThreadPoolExecutor(max_workers=3) as pool:
        readers = list(pool.map(lambda _: fetch(proxy, target), range(3)))
    done = proxy.wait_event(target, "done", ORIGIN_FINISH_SECONDS)
    ua1_response = ua1.resume()

    assert done is not None
    for reader in readers:
        assert reader.body == body_bytes(target, LARGE_SIZE)
    assert ua1_response.body == body_bytes(target, LARGE_SIZE)
    assert len(proxy.events(target, "request")) == 1
    assert proxy.fill_count() == 1


def test_max_doc_size_disables_fill(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Setting max_doc_size at run time turns the fill mode off.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    result = proxy.ats.traffic_ctl("config", "set", "proxy.config.cache.max_doc_size", "100000000")
    assert result.returncode == 0, result.output
    deadline = time.monotonic() + 10
    while "100000000" not in proxy.ats.traffic_ctl("config", "get", "proxy.config.cache.max_doc_size").stdout:
        assert time.monotonic() < deadline, "max_doc_size did not change"
        time.sleep(0.1)
    target = f"/max-doc-size?size={MEDIUM_SIZE}"
    response = fetch(proxy, target)

    assert response.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == 0


@pytest.mark.parametrize(
    ("global_rww", "rule_rww", "expected_fills"),
    [(1, 0, 0), (0, 1, 1)],
    ids=["rule-off", "rule-on"],
)
def test_read_while_writer_override(
    ats_factory: ATSFactory, services: ServiceFactory, global_rww: int, rule_rww: int, expected_fills: int
) -> None:
    """The rule's read-while-writer setting, not the global one, decides whether the fill mode applies.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param global_rww: Global value of ``proxy.config.cache.enable_read_while_writer``.
    :param rule_rww: The value the remap rule overrides it with.
    :param expected_fills: Number of transactions that must take the fill mode.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        remap_options=f"@plugin=conf_remap.so @pparam=proxy.config.cache.enable_read_while_writer={rule_rww}",
        records={"proxy.config.cache.enable_read_while_writer": global_rww},
    )
    target = f"/rww-override?size={MEDIUM_SIZE}"
    response = fetch(proxy, target)

    assert response.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == expected_fills


@pytest.mark.parametrize(
    ("global_fill", "rule_fill", "expected_fills"),
    [(1, 0, 0), (0, 1, 1)],
    ids=["rule-off", "rule-on"],
)
def test_fill_override(
    ats_factory: ATSFactory, services: ServiceFactory, global_fill: int, rule_fill: int, expected_fills: int
) -> None:
    """The rule's fill setting, not the global one, decides whether the fill mode applies.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param global_fill: Global value of ``proxy.config.http.cache.read_while_writer_fill``.
    :param rule_fill: The value the remap rule overrides it with.
    :param expected_fills: Number of transactions that must take the fill mode.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        is_fill_enabled=bool(global_fill),
        remap_options=f"@plugin=conf_remap.so @pparam=proxy.config.http.cache.read_while_writer_fill={rule_fill}",
    )
    target = f"/fill-override?size={MEDIUM_SIZE}"
    response = fetch(proxy, target)

    assert response.body == body_bytes(target, MEDIUM_SIZE)
    assert proxy.fill_count() == expected_fills


def test_followed_redirect(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A miss that ATS follows to a redirect target fills the cache from the target and serves the client from it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        records={"proxy.config.http.number_of_redirections": 1, "proxy.config.http.redirect.actions": "self:follow"},
    )
    location = f"/redirect-target?size={MEDIUM_SIZE}"
    target = f"/redirect?redirect={quote(location, safe='')}"
    response = fetch(proxy, target)

    assert response.status == 200
    assert response.body == body_bytes(location, MEDIUM_SIZE)
    assert proxy.fill_count() == 1

    cached = fetch_cached(proxy, target)

    assert cached.body == body_bytes(location, MEDIUM_SIZE)
    assert "hit" in cached.headers.get("x-cache", "")
    assert len(proxy.events(target, "request")) == 1
    assert len(proxy.events(location, "request")) == 1


def test_origin_cut_while_waiting(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """When the origin fails before the client's reader opens, the client gets a clean 502 and nothing is cached.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        remap_options="@plugin=header_rewrite.so @pparam=rww_fill_send_response.conf",
        config_files={"rww_fill_send_response.conf": "cond %{SEND_RESPONSE_HDR_HOOK}\n  set-header X-Send-Response-Hook seen\n"},
    )
    target = f"/cut-waiting?size={LARGE_SIZE}&cut_after=1000"
    read_errors_before = metric(proxy, "proxy.process.http.cache_read_errors")
    response = fetch(proxy, target)
    second = fetch(proxy, target)

    assert response.status == 502
    # The origin's 200 never reached the client, so none of its fields may leak into the 502.
    assert "x-origin" not in response.headers
    # The SEND_RESPONSE_HDR hooks run for the 502 as for any error response.
    assert response.headers.get("x-send-response-hook") == "seen"
    assert b"Temporary Error" in response.body
    assert second.status == 502
    assert len(proxy.events(target, "request")) == 2
    assert proxy.fill_count() == 2
    # The origin was reached and cut the body, which the log keeps rather than a connect failure.
    assert proxy.log_codes(target, 2) == ["ERR_READ_ERROR", "ERR_READ_ERROR"]
    assert metric(proxy, "proxy.process.http.cache_read_errors") == read_errors_before

    control = fetch(proxy, f"/cut-waiting-control?size={MEDIUM_SIZE}")

    assert control.status == 200
    assert control.headers.get("x-origin") == "rww-fill"
    assert control.headers.get("x-send-response-hook") == "seen"


def test_ua1_waits_past_inactivity_timeout(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A client waiting for its reader longer than its inactivity timeout still gets the whole response.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services, records={"proxy.config.http.transaction_no_activity_timeout_in": 1})
    size = 2 * MEDIUM_SIZE
    target = f"/wait-past-timeout?size={size}&delay_body=3&rate={MEDIUM_SIZE}"
    response = fetch(proxy, target, timeout=15)

    assert response.status == 200
    assert response.body == body_bytes(target, size)
    assert proxy.fill_count() == 1


def metric(proxy: Proxy, name: str) -> int:
    """Return the current value of a metric.

    :param proxy: The ATS to ask.
    :param name: Metric name.
    """
    result = proxy.ats.traffic_ctl("metric", "get", name)
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def assert_filled(proxy: Proxy, target: str, size: int) -> None:
    """Check that the origin finished and the object is served from the cache whole.

    :param proxy: The ATS in front of the origin.
    :param target: Request path and query.
    :param size: Body bytes of the object.
    """
    assert proxy.wait_event(target, "done", 15) is not None, "the fill did not finish"
    cached = fetch_cached(proxy, target)
    assert "hit" in cached.headers.get("x-cache", ""), cached.headers
    assert cached.body == body_bytes(target, size)
    assert len(proxy.events(target, "request")) == 1
    assert proxy.ats.is_running


@pytest.mark.parametrize("how", ["fin", "rst", "timeout", "h2-fin", "h2-rst"])
def test_ua1_leaves_while_waiting(ats_factory: ATSFactory, services: ServiceFactory, how: str) -> None:
    """A client that leaves before its reader opens does not end the fill.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param how: Whether the client closes, resets, or times out, and over HTTP/2 for the ``h2-`` cases.
    """
    records: dict[str, object] = {}
    if how == "timeout":
        # The inactivity timeout does not run while the client waits for its reader.
        records["proxy.config.http.transaction_active_timeout_in"] = 1
    protocol = "h1"
    if how.startswith("h2-"):
        protocol = "h2"
    proxy = start_proxy(ats_factory, services, enable_tls=protocol == "h2", records=records)
    total_before = metric(proxy, "proxy.process.http.background_fill_total_count")
    size = 2 * MEDIUM_SIZE
    # Paced, so the fill is still running whichever way the departure is noticed.
    target = f"/leave-waiting?size={size}&delay_body=3&rate={MEDIUM_SIZE}&how={how}"
    ua1 = stalled_client(proxy, target, protocol)
    assert proxy.wait_event(target, "request", 5) is not None
    deadline = time.monotonic() + 5
    while proxy.fill_count() == 0:
        assert time.monotonic() < deadline, "the fill did not start"
        time.sleep(0.1)
    assert READER_OPEN not in proxy.debug_log(), "the reader opened before the client left"
    if how == "timeout":
        time.sleep(2)
    else:
        ua1.leave(is_reset=how.endswith("rst"))

    assert_filled(proxy, target, size)
    assert metric(proxy, "proxy.process.http.background_fill_total_count") == total_before + 1
    # A plain HTTP/1.1 client may half-close and keep reading, so only the others are detached before the reader opens.
    is_detached_early = how != "fin" and how != "rst"
    assert (WAITING_DETACHED in proxy.debug_log()) == is_detached_early
    if how == "timeout":
        ua1.leave(is_reset=False)


@pytest.mark.parametrize(
    ("protocol", "is_reset"),
    [("h1", False), ("h1", True), ("h2", False), ("h2", True)],
    ids=["h1-fin", "h1-rst", "h2-fin", "h2-rst"],
)
def test_ua1_leaves_while_reading(ats_factory: ATSFactory, services: ServiceFactory, protocol: str, is_reset: bool) -> None:
    """A client that leaves while it reads from the fill does not end the fill or the transaction.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param protocol: Protocol of the client.
    :param is_reset: Whether the client resets the connection instead of closing it.
    """
    proxy = start_proxy(ats_factory, services, enable_tls=protocol == "h2")
    size = 4 * MEDIUM_SIZE
    target = f"/leave-reading?size={size}&rate={MEDIUM_SIZE}&p={protocol}&rst={int(is_reset)}"
    total_before = metric(proxy, "proxy.process.http.background_fill_total_count")
    ua1 = stalled_client(proxy, target, protocol)
    ua1.read_some(FRAGMENT_SIZE)
    ua1.leave(is_reset)

    assert_filled(proxy, target, size)
    assert metric(proxy, "proxy.process.http.background_fill_total_count") == total_before + 1


def test_ua1_times_out_while_reading(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Once its reader opens, a client that stops reading times out, and the fill goes on as a background fill.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    records = {
        "proxy.config.http.transaction_no_activity_timeout_in": 1,
        # A send buffer the kernel can grow would let ATS keep writing until the fill ends, so the client never times out.
        "proxy.config.net.sock_send_buffer_size_in": CLIENT_RECEIVE_BUFFER,
    }
    proxy = start_proxy(ats_factory, services, records=records)
    size = LARGE_SIZE
    target = f"/timeout-reading?size={size}&rate={2 * MEDIUM_SIZE}"
    total_before = metric(proxy, "proxy.process.http.background_fill_total_count")
    ua1 = StalledClient(proxy.ats.http_port, target)
    ua1.read_some(FRAGMENT_SIZE)

    assert_filled(proxy, target, size)
    assert metric(proxy, "proxy.process.http.background_fill_total_count") == total_before + 1
    ua1.leave(is_reset=False)


def test_ua1_completes_before_fill(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """An HTTP/2 client that reads the whole object from the fill leaves the transaction to finish cleanly.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services, enable_tls=True)
    size = 2 * FRAGMENT_SIZE + 1000
    target = f"/complete?size={size}&rate={4 * FRAGMENT_SIZE}"
    response = H2StalledClient(proxy.ats.https_port, target).resume()

    assert response.status == 200
    assert response.body == body_bytes(target, size)
    assert_filled(proxy, target, size)


def test_keep_alive_next_request_waits(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """The next request on the filling client's HTTP/1.1 connection is answered.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    target = f"/keep-alive?size={MEDIUM_SIZE}&rate={4 * MEDIUM_SIZE}"
    connection = http.client.HTTPConnection("127.0.0.1", proxy.ats.http_port, timeout=10)
    try:
        connection.request("GET", target)
        first = connection.getresponse()
        first_body = first.read()
        connection.request("GET", target, headers={"X-Debug": "x-cache"})
        second = connection.getresponse()
        second_body = second.read()
    finally:
        connection.close()

    assert first.status == 200
    assert first_body == body_bytes(target, MEDIUM_SIZE)
    assert second.status == 200
    assert "hit" in (second.getheader("x-cache") or "")
    assert second_body == body_bytes(target, MEDIUM_SIZE)


def test_background_fill_metrics(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A client that leaves mid-fill is counted as a background fill, which ends when the fill does.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    total_before = metric(proxy, "proxy.process.http.background_fill_total_count")
    size = 4 * MEDIUM_SIZE
    target = f"/metrics?size={size}&rate={MEDIUM_SIZE}"
    ua1 = StalledClient(proxy.ats.http_port, target)
    ua1.read_some(FRAGMENT_SIZE)
    ua1.leave(is_reset=False)

    assert_filled(proxy, target, size)
    assert metric(proxy, "proxy.process.http.background_fill_total_count") == total_before + 1
    assert metric(proxy, "proxy.process.http.background_fill_current_count") == 0


@pytest.mark.parametrize("when", ["reading", "waiting"])
def test_background_fill_threshold_override(ats_factory: ATSFactory, services: ServiceFactory, when: str) -> None:
    """A per-rule background fill threshold still decides whether the fill outlives an early client.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param when: Whether the client leaves while it reads, or times out before its reader opens.
    """
    if when == "waiting":
        # The inactivity timeout does not run while the client waits for its reader.
        records = {"proxy.config.http.transaction_active_timeout_in": 1}
    else:
        records = {"proxy.config.http.transaction_no_activity_timeout_in": 1}
    proxy = start_proxy(
        ats_factory,
        services,
        remap_options="@plugin=conf_remap.so @pparam=proxy.config.http.background_fill_completed_threshold=0.9",
        records=records,
    )
    size = 4 * MEDIUM_SIZE
    target = f"/threshold?size={size}&rate={MEDIUM_SIZE}&when={when}"
    if when == "waiting":
        target += "&delay_body=3"
    ua1 = StalledClient(proxy.ats.http_port, target)
    if when == "reading":
        ua1.read_some(FRAGMENT_SIZE)
        ua1.leave(is_reset=False)

    assert proxy.wait_event(target, "done", 6) is None
    # The abandoned transaction must end, not linger with its fill gone.
    deadline = time.monotonic() + 5
    while metric(proxy, "proxy.process.http.current_client_transactions") != 0:
        assert time.monotonic() < deadline, "the transaction did not end after its fill was aborted"
        time.sleep(0.1)
    # Nothing was cached, so the next request goes to the origin again.
    second = StalledClient(proxy.ats.http_port, target)
    deadline = time.monotonic() + 5
    while len(proxy.events(target, "request")) < 2:
        assert time.monotonic() < deadline, "the next request was not sent to the origin"
        time.sleep(0.1)
    second.leave(is_reset=False)
    if when == "waiting":
        ua1.leave(is_reset=False)


def test_fill_outlives_its_client_for_other_readers(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A fill whose client leaves before the threshold goes on while another rule's reader still needs the object.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(
        ats_factory,
        services,
        prefix_rules={"/slow/": "@plugin=conf_remap.so @pparam=proxy.config.http.background_fill_completed_threshold=0.9"},
    )
    size = 4 * MEDIUM_SIZE
    target = f"/other-readers?size={size}&rate={MEDIUM_SIZE}"
    ua1 = StalledClient(proxy.ats.http_port, f"/slow{target}")
    ua1.read_some(FRAGMENT_SIZE)
    reader = StalledClient(proxy.ats.http_port, target)
    reader.read_some(FRAGMENT_SIZE)
    ua1.leave(is_reset=False)

    response = reader.resume()
    assert response.body == body_bytes(target, size)
    assert len(proxy.events(target, "request")) == 1
    assert proxy.fill_count() == 1


def test_origin_cut_while_reading(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """When the origin fails after the client started reading, the client is cut short and nothing is cached.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    size = 4 * MEDIUM_SIZE
    target = f"/cut-reading?size={size}&rate={MEDIUM_SIZE}&cut_after={3 * FRAGMENT_SIZE}"
    response = StalledClient(proxy.ats.http_port, target).resume()
    StalledClient(proxy.ats.http_port, target).resume()

    assert response.status == 200
    assert len(response.body) < size
    assert len(proxy.events(target, "request")) == 2
    codes = proxy.log_codes(target, 2)
    assert codes == ["ERR_READ_ERROR", "ERR_READ_ERROR"], codes


def test_cache_write_failure_while_reading(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A cache write that fails during the fill is logged as a cache failure, not as the origin's.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    size = 4 * MEDIUM_SIZE
    target = f"/write-fails?size={size}&rate={MEDIUM_SIZE}"
    ua1 = StalledClient(proxy.ats.http_port, target)
    ua1.read_some(FRAGMENT_SIZE)
    # Lowering the limit mid-fill makes the writer's next fragment fail.
    result = proxy.ats.traffic_ctl("config", "set", "proxy.config.cache.max_doc_size", str(2 * FRAGMENT_SIZE))
    assert result.returncode == 0, result.output
    response = ua1.resume()

    assert len(response.body) < size
    codes = proxy.log_codes(target, 1)
    assert codes and codes[0].startswith("TCP_SWAPFAIL"), codes


def test_cache_write_failure_while_waiting(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A cache write that fails before the client's reader opens gives a 502 that is logged as a cache failure.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    # max_doc_size takes effect at the next config update, which by default can come after the body has started.
    proxy = start_proxy(ats_factory, services, records={"proxy.config.config_update_interval_ms": 100})
    target = f"/write-fails-waiting?size={MEDIUM_SIZE}&delay_body=3"
    read_errors_before = metric(proxy, "proxy.process.http.cache_read_errors")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(fetch, proxy, target)
        # max_doc_size also keeps a response out of fill mode, so lower it only once the fill has started.
        deadline = time.monotonic() + 10
        while proxy.fill_count() == 0 and time.monotonic() < deadline:
            time.sleep(0.05)
        assert proxy.fill_count() == 1
        # Lowering the limit below one fragment before the body arrives makes the writer's first fragment fail.
        result = proxy.ats.traffic_ctl("config", "set", "proxy.config.cache.max_doc_size", str(FRAGMENT_SIZE // 2))
        assert result.returncode == 0, result.output
        response = future.result()

    assert response.status == 502
    assert proxy.fill_count() == 1
    assert proxy.log_codes(target, 1) == ["TCP_SWAPFAIL_MISS"]
    assert metric(proxy, "proxy.process.http.cache_read_errors") == read_errors_before + 1


def test_origin_chunked_truncation_while_reading(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A chunked origin body that stops before its last chunk is an origin error, not a cache read failure.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    size = 4 * MEDIUM_SIZE
    target = f"/cut-chunked?size={size}&chunked=1&rate={MEDIUM_SIZE}&cut_after={3 * FRAGMENT_SIZE}"
    response = StalledClient(proxy.ats.http_port, target).resume()

    assert response.status == 200
    assert len(response.body) < size
    codes = proxy.log_codes(target, 1)
    assert codes and codes[0].startswith("ERR_"), codes


def test_empty_chunked_body(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A chunked response with no body reaches the client as an empty 200, not a 502.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    proxy = start_proxy(ats_factory, services)
    # Whether the writer has already left when the reader looks depends on timing, so try several objects.
    responses = [fetch(proxy, f"/empty?size=0&chunked=1&n={n}") for n in range(20)]

    assert [r.status for r in responses] == [200] * 20
    assert all(r.body == b"" for r in responses)
    assert proxy.fill_count() == 20


@pytest.mark.parametrize("is_leaving", [False, True], ids=["reads-all", "leaves"])
def test_response_plugin_agent(ats_factory: ATSFactory, services: ServiceFactory, is_leaving: bool) -> None:
    """A plugin agent on the client response sees the body, and survives the client leaving.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param is_leaving: Whether the client leaves part way through the body.
    """
    proxy = start_proxy(ats_factory, services, plugins=("rww_fill_response_sink.so",))
    size = 4 * MEDIUM_SIZE
    target = f"/agent?size={size}&rate={4 * MEDIUM_SIZE}&leave={int(is_leaving)}"
    if is_leaving:
        ua1 = StalledClient(proxy.ats.http_port, target)
        ua1.read_some(FRAGMENT_SIZE)
        ua1.leave(is_reset=True)
        assert_filled(proxy, target, size)
    else:
        response = fetch(proxy, target)
        assert response.body == body_bytes(target, size)
        deadline = time.monotonic() + 5
        while f"consumed {size} bytes" not in proxy.debug_log():
            assert time.monotonic() < deadline, "the plugin agent did not see the whole body"
            time.sleep(0.1)
    assert proxy.fill_count() == 1


def test_h2_origin_is_not_filled(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """An HTTP/2 origin takes the usual path, since a trailer it may send is announced only when it arrives.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    """
    origin_port = services.allocate_port()
    ssl_directory = TEST_DIRECTORY.parents[1] / "tools/ssl"
    origin = services.process(
        "h2-origin",
        (
            sys.executable,
            TEST_DIRECTORY.parent / "chunked_encoding" / "h2_end_stream_origin.py",
            str(origin_port),
            str(ssl_directory / "server.pem"),
            str(ssl_directory / "server.key"),
        ),
        ready_port=origin_port,
    )
    proxy = start_proxy(
        ats_factory,
        services,
        remap_target=f"https://127.0.0.1:{origin_port}/",
        records={
            "proxy.config.ssl.client.alpn_protocols": "h2,http/1.1",
            "proxy.config.ssl.client.verify.server.policy": "PERMISSIVE",
        },
    )
    origin.start()
    response = fetch(proxy, "/data-end-stream", timeout=15)

    assert response.status == 200
    assert response.body == b"x" * 60000
    assert proxy.fill_count() == 0
