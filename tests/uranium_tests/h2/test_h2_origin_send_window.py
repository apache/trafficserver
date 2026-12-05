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
"""A request body blocked on an HTTP/2 origin's stream window resumes, and re-drives, when the origin reopens it."""

import socket
import sys
from pathlib import Path

from tools.uranium.services import ATSFactory, ServiceFactory

from .origin_test_helpers import configure_h2_origin, finish_origin
from .window_client import DEFAULT_WINDOW, TIMEOUT, redrive_mismatches

BODY_LENGTH = DEFAULT_WINDOW - 1  # Within ATS's connection send window, so only the stream window blocks.


def read_response(client: socket.socket) -> bytes:
    """Read one HTTP/1.1 response with a Content-Length.

    :param client: A connection to ATS with a request sent on it.
    """
    response = b""
    while b"\r\n\r\n" not in response:
        data = client.recv(65535)
        assert data, f"ATS closed the connection after {response!r}"
        response += data
    head, body = response.split(b"\r\n\r\n", 1)
    length = next(
        (int(line.split(b":", 1)[1]) for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")), None
    )
    assert length is not None, f"no Content-Length in the response head {head!r}"
    while len(body) < length:
        data = client.recv(65535)
        assert data, f"ATS closed the connection after {response!r}"
        body += data
    return head + b"\r\n\r\n" + body


def test_h2_origin_send_window(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """POST a body that the origin's stream window blocks twice; it reopens by WINDOW_UPDATE, then by SETTINGS.

    :param ats_factory: Proxy factory.
    :param services: Origin factory.
    """
    directory = Path(__file__).parent
    port = services.allocate_port()
    ats = configure_h2_origin(ats_factory, port, **{"proxy.config.diags.debug.tags": "http2_con"})
    stop = ats.run_directory / "stop-origin"
    ssl = Path(__file__).parents[2] / "tools/ssl"
    origin = services.process(
        "origin",
        [
            sys.executable,
            directory / "send_window_origin.py",
            str(port),
            ssl / "server.pem",
            ssl / "server.key",
            str(BODY_LENGTH),
            stop,
        ],
        ready_port=port,
    )
    origin.start()
    ats.start()

    with socket.create_connection(("127.0.0.1", ats.http_port), timeout=TIMEOUT) as client:
        client.sendall(f"POST /upload HTTP/1.1\r\nHost: window.example\r\nContent-Length: {BODY_LENGTH}\r\n\r\n".encode())
        # The body follows the origin's SETTINGS, so ATS sends it against the origin's window, not the default.
        origin.wait_for_output(r"^ready$")
        client.sendall(b"p" * BODY_LENGTH)
        response = read_response(client)
    assert response.startswith(b"HTTP/1.1 200 "), response
    assert response.endswith(b"\r\n\r\nok"), response
    output = origin.wait_for_output(rf"^received={BODY_LENGTH}$")

    finish_origin(services, origin, stop)
    ats.stop()
    mismatches = redrive_mismatches(ats.traffic_out.read_text(errors="replace"), output)
    assert not mismatches, "\n".join(mismatches)
