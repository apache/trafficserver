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
"""Origin for the read-while-writer fill tests.

The query string of each request chooses the response: ``size`` (body bytes), ``chunked=1``, ``rate`` (bytes per
second, 0 for full speed), ``delay_body`` (seconds between the header and the body), ``cut_after`` (body bytes sent
before closing the connection), ``continue=1`` (send ``100 Continue`` first), ``vary=1`` (``Vary: X-Test``),
``replace=1`` (each request for the URL gets a new body and ETag, and the first one goes stale after a second), and
``redirect`` (send a ``no-store`` ``307`` to this location instead). Every response carries ``X-Origin: rww-fill``, so a
test can tell the origin's header fields from ones ATS made up.

Every request, finished body and cut is written to the ``--log`` file as one JSON object per line, with the
wall-clock time, so a test can tell when the origin finished relative to its clients.
"""

from __future__ import annotations

import argparse
import json
import socket
import socketserver
import threading
import time
import zlib
from typing import cast
from urllib.parse import parse_qs, urlsplit

SEND_BLOCK = 16 * 1024
ORIGIN_FIELD = "X-Origin: rww-fill"


def body_bytes(url: str, size: int, version: int = 0) -> bytes:
    """Return the body the origin sends for a URL.

    The bytes depend on the position, the URL and the version, so a wrong offset or a wrong object both show up as
    a mismatch.

    :param url: Request target as the client sent it, path and query.
    :param size: Number of body bytes.
    :param version: Which response of a ``replace=1`` URL this is, starting at 1; 0 otherwise.
    """
    seed = zlib.crc32(f"{url}#{version}".encode())
    cycle = bytes((seed + i) % 256 for i in range(251))
    return (cycle * (size // len(cycle) + 1))[:size]


class Log:
    """Appends origin events to the log file shared with the test."""

    def __init__(self, path: str) -> None:
        """Open the log.

        :param path: File the events are appended to.
        """
        self._path = path
        self._lock = threading.Lock()

    def write(self, url: str, event: str) -> None:
        """Record one event.

        :param url: Request target the event belongs to.
        :param event: One of ``request``, ``done`` or ``cut``.
        """
        line = json.dumps({"path": url, "event": event, "t": time.time()})
        with self._lock, open(self._path, "a", encoding="utf-8") as log:
            log.write(line + "\n")


class Handler(socketserver.BaseRequestHandler):
    """Serves one request per connection."""

    def handle(self) -> None:
        """Read one request and send the response its query asks for."""
        server = cast(Server, self.server)
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.request.recv(4096)
            if not chunk:
                return
            data += chunk
        request_line = data.split(b"\r\n", 1)[0].decode()
        url = request_line.split(" ")[1]
        query = {k: v[0] for k, v in parse_qs(urlsplit(url).query).items()}
        server.log.write(url, "request")

        if "redirect" in query:
            fields = [f"Location: {query['redirect']}", "Cache-Control: no-store", "Content-Length: 0", "Connection: close"]
            head = "\r\n".join(["HTTP/1.1 307 Temporary Redirect", *fields, ORIGIN_FIELD])
            self.request.sendall(f"{head}\r\n\r\n".encode())
            server.log.write(url, "done")
            return

        size = int(query.get("size", "0"))
        rate = int(query.get("rate", "0"))
        cut_after = int(query.get("cut_after", "-1"))
        is_chunked = query.get("chunked") == "1"
        version = 0
        max_age = 300
        if query.get("replace") == "1":
            version = server.next_version(url)
            if version == 1:
                max_age = 1

        body = body_bytes(url, size, version)
        headers = ["HTTP/1.1 200 OK", f"Cache-Control: max-age={max_age}", "Connection: close", ORIGIN_FIELD]
        if is_chunked:
            headers.append("Transfer-Encoding: chunked")
        else:
            headers.append(f"Content-Length: {size}")
        if query.get("vary") == "1":
            headers.append("Vary: X-Test")
        if version:
            headers.append(f'ETag: "v{version}"')

        if query.get("continue") == "1":
            self.request.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
        self.request.sendall(("\r\n".join(headers) + "\r\n\r\n").encode())
        time.sleep(float(query.get("delay_body", "0")))

        start = time.monotonic()
        sent = 0
        while sent < size:
            block = body[sent : sent + SEND_BLOCK]
            if 0 <= cut_after <= sent + len(block):
                block = block[: max(0, cut_after - sent)]
            if block:
                if is_chunked:
                    self.request.sendall(f"{len(block):x}\r\n".encode() + block + b"\r\n")
                else:
                    self.request.sendall(block)
            sent += len(block)
            if 0 <= cut_after <= sent:
                server.log.write(url, "cut")
                self.request.shutdown(socket.SHUT_RDWR)
                return
            if rate > 0:
                wait = start + sent / rate - time.monotonic()
                if wait > 0:
                    time.sleep(wait)
        if is_chunked:
            self.request.sendall(b"0\r\n\r\n")
        server.log.write(url, "done")


class Server(socketserver.ThreadingTCPServer):
    """Threaded origin that keeps per-URL response versions."""

    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, port: int, log: Log) -> None:
        """Listen on a loopback port.

        :param port: TCP port to listen on.
        :param log: Event log shared with the test.
        """
        super().__init__(("127.0.0.1", port), Handler)
        self.log = log
        self._versions: dict[str, int] = {}
        self._lock = threading.Lock()

    def next_version(self, url: str) -> int:
        """Return the version of the next response for a ``replace=1`` URL.

        :param url: Request target the version counts for.
        """
        with self._lock:
            self._versions[url] = self._versions.get(url, 0) + 1
            return self._versions[url]


def main() -> None:
    """Run the origin until it is killed."""
    parser = argparse.ArgumentParser()
    parser.add_argument("port", type=int)
    parser.add_argument("--log", required=True)
    arguments = parser.parse_args()
    with Server(arguments.port, Log(arguments.log)) as server:
        server.serve_forever()


if __name__ == "__main__":
    main()
