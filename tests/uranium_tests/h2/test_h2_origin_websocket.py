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
"""WebSocket upgrades to an HTTP/2-capable TLS origin must negotiate HTTP/1.1."""

import base64
import hashlib
import socket
import ssl
import threading
from pathlib import Path

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import RequestReceived

from tools.uranium.services import ATSFactory, ServiceFactory

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
WS_KEY = "dGhlIHNhbXBsZSBub25jZQ=="
WS_ACCEPT = base64.b64encode(hashlib.sha1((WS_KEY + WS_GUID).encode("ascii")).digest()).decode("ascii")


def _read_http1_headers(sock: ssl.SSLSocket) -> tuple[bytes, bytes]:
    """Read until the end of HTTP/1 headers and return (header_block, remainder)."""
    buf = bytearray()
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf.extend(chunk)
    idx = buf.find(b"\r\n\r\n")
    if idx == -1:
        return bytes(buf), b""
    return bytes(buf[:idx]), bytes(buf[idx + 4 :])


class _DualProtocolOrigin:
    """TLS origin offering h2 and http/1.1 that supports HTTP/2 GET and HTTP/1.1 WebSocket echo."""

    def __init__(self, port: int, cert: Path, key: Path) -> None:
        self.port = port
        self._ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self._ctx.load_cert_chain(certfile=str(cert), keyfile=str(key))
        self._ctx.set_alpn_protocols(["h2", "http/1.1"])
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", port))
        self._sock.listen(16)
        self._sock.settimeout(0.5)
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self.requests: list[tuple[str, str]] = []
        self._threads: list[threading.Thread] = []
        self._accept_thread = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self) -> None:
        self._accept_thread.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._accept_thread.join(timeout=5)
        for t in self._threads:
            t.join(timeout=5)

    def _record(self, proto: str, path: str) -> None:
        with self._lock:
            self.requests.append((proto, path))

    def _accept_loop(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(target=self._handle_conn, args=(conn,), daemon=True)
            t.start()
            self._threads.append(t)

    def _handle_conn(self, raw: socket.socket) -> None:
        try:
            raw.settimeout(10)
            with self._ctx.wrap_socket(raw, server_side=True) as tls:
                alpn = tls.selected_alpn_protocol()
                if alpn == "h2":
                    self._handle_h2(tls)
                else:
                    self._handle_h1(tls, alpn or "no-alpn")
        except (OSError, ssl.SSLError):
            pass

    def _handle_h2(self, tls: ssl.SSLSocket) -> None:
        conn = H2Connection(config=H2Configuration(client_side=False, header_encoding="utf-8"))
        conn.initiate_connection()
        tls.sendall(conn.data_to_send())
        tls.settimeout(0.5)
        while not self._stop.is_set():
            try:
                data = tls.recv(65536)
            except socket.timeout:
                continue
            if not data:
                break
            for event in conn.receive_data(data):
                if isinstance(event, RequestReceived):
                    headers = dict(event.headers)
                    path = headers.get(":path", "")
                    self._record("h2", path)
                    conn.send_headers(
                        event.stream_id,
                        [(":status", "200"), ("content-length", "5"), ("content-type", "text/plain")],
                    )
                    conn.send_data(event.stream_id, b"h2-ok", end_stream=True)
            out = conn.data_to_send()
            if out:
                tls.sendall(out)

    def _handle_h1(self, tls: ssl.SSLSocket, proto: str) -> None:
        header_block, remainder = _read_http1_headers(tls)
        if not header_block:
            return
        lines = header_block.decode("latin1").split("\r\n")
        parts = lines[0].split(" ")
        path = parts[1] if len(parts) >= 2 else ""
        hdrs: dict[str, str] = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                hdrs[k.strip().lower()] = v.strip()
        self._record(proto, path)
        if hdrs.get("upgrade", "").lower() == "websocket" and "sec-websocket-key" in hdrs:
            accept = base64.b64encode(hashlib.sha1((hdrs["sec-websocket-key"] + WS_GUID).encode("ascii")).digest()).decode("ascii")
            resp = (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\n"
                "\r\n"
            ).encode("ascii")
            tls.sendall(resp)
            if remainder:
                tls.sendall(remainder)
            tls.settimeout(2)
            while not self._stop.is_set():
                try:
                    data = tls.recv(4096)
                except socket.timeout:
                    break
                if not data:
                    break
                tls.sendall(data)
        else:
            tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nh1-ok")


def _tls_h1_client(port: int, server_name: str = "ws2.test") -> ssl.SSLSocket:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.set_alpn_protocols(["http/1.1"])
    raw = socket.create_connection(("127.0.0.1", port), timeout=10)
    return ctx.wrap_socket(raw, server_hostname=server_name)


def _send_ws_upgrade(sock: ssl.SSLSocket, port: int, path: str, payload: bytes) -> None:
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: ws2.test:{port}\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        f"Sec-WebSocket-Key: {WS_KEY}\r\n"
        "\r\n"
    ).encode("ascii")
    sock.sendall(req)
    header_block, remainder = _read_http1_headers(sock)
    text = header_block.decode("latin1")
    assert text.startswith("HTTP/1.1 101 "), f"Expected 101 Switching Protocols, got:\n{text}"
    assert f"Sec-WebSocket-Accept: {WS_ACCEPT}" in text, f"Missing Sec-WebSocket-Accept in:\n{text}"

    sock.sendall(payload)
    echoed = bytearray(remainder)
    while len(echoed) < len(payload):
        chunk = sock.recv(4096)
        assert chunk, "Tunnel closed before echoing payload"
        echoed.extend(chunk)
    assert bytes(echoed[: len(payload)]) == payload


def test_h2_origin_websocket_upgrade(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """WebSocket upgrades negotiate HTTP/1.1 to origin even when h2 is configured and pooled."""
    port = services.allocate_port()
    ssl_dir = Path(__file__).parents[2] / "tools/ssl"
    origin = _DualProtocolOrigin(port, ssl_dir / "server.pem", ssl_dir / "server.key")
    origin.start()

    try:
        ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
        ats.add_default_ssl_files()
        ats.records.update(
            {
                "proxy.config.ssl.client.alpn_protocols": "h2,http/1.1",
                "proxy.config.ssl.client.verify.server.policy": "PERMISSIVE",
                "proxy.config.http.server_session_sharing.pool": "thread",
                "proxy.config.http.server_session_sharing.match": "ip",
                "proxy.config.exec_thread.autoconfig.enabled": 0,
                "proxy.config.exec_thread.limit": 1,
                "proxy.config.diags.debug.enabled": 1,
                "proxy.config.diags.debug.tags": "http|http2|ssl_alpn",
            }
        )
        ats.remap_config.add_line(f"map https://ws2.test:{ats.https_port}/ https://127.0.0.1:{port}/")
        ats.remap_config.add_line(f"map wss://ws2.test:{ats.https_port}/ wss://127.0.0.1:{port}/")
        ats.start()

        # 1. Direct WebSocket upgrade with h2,http/1.1 configured globally.
        with _tls_h1_client(ats.https_port) as client:
            _send_ws_upgrade(client, ats.https_port, "/feed-direct", b"hello-direct")

        # 2. Warm an HTTP/2 origin session on the same thread, then send a WebSocket
        #    upgrade on the same keep-alive connection and on a fresh connection.
        with _tls_h1_client(ats.https_port) as client:
            client.sendall(f"GET /warm HTTP/1.1\r\nHost: ws2.test:{ats.https_port}\r\nConnection: keep-alive\r\n\r\n".encode())
            hdrs, rem = _read_http1_headers(client)
            assert hdrs.startswith(b"HTTP/1.1 200 "), hdrs
            body = bytearray(rem)
            while len(body) < 5:
                chunk = client.recv(4096)
                assert chunk
                body.extend(chunk)
            assert bytes(body[:5]) == b"h2-ok"

            _send_ws_upgrade(client, ats.https_port, "/feed-same-conn", b"hello-same-conn")

        with _tls_h1_client(ats.https_port) as client:
            _send_ws_upgrade(client, ats.https_port, "/feed-pooled", b"hello-pooled")

        ats.stop()

        by_path = {path: proto for proto, path in origin.requests}
        assert by_path.get("/warm") == "h2", f"Expected /warm over h2, got {origin.requests}"
        assert by_path.get("/feed-direct") != "h2", f"Expected /feed-direct over HTTP/1.1, got {origin.requests}"
        assert by_path.get("/feed-same-conn") != "h2", f"Expected /feed-same-conn over HTTP/1.1, got {origin.requests}"
        assert by_path.get("/feed-pooled") != "h2", f"Expected /feed-pooled over HTTP/1.1, got {origin.requests}"
    finally:
        origin.stop()
