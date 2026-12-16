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
"""Origin TLS handshakes complete whichever path opens the connection."""

import sys
import time
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory, Curl, ServiceFactory

# Logged when the connection is opened through a connection attempt that other requests may join.
QUEUED = "Queue multiplexed request"
# Logged when an Authorization header keeps the server session out of the pool.
PRIVATE = "Setting server session to private for authorization headers"
# Seconds the relay holds the origin's first handshake reply: longer than the client handshake
# limit the delayed case sets, and with the relay's pause still shorter than the connect timeout.
RELAY_DELAY = 2


@pytest.mark.parametrize("handshake", ("prompt", "delayed"))
@pytest.mark.parametrize("session", ("shared", "private"))
def test_origin_tls_handshake(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, session: str, handshake: str) -> None:
    """A request reaches a TLS origin whether its connection is shared or private.

    A shared session waits on a connection attempt that other requests may join; a private one,
    here caused by an Authorization header, has the transaction open the connection itself. The
    origin's handshake reply arrives as incoming data, which on some event loops is not reported
    as write readiness, so the handshake has to be driven by reads on both paths. The connect
    timeout is short and not retried, so a stalled handshake fails the request quickly.

    In the delayed case, a relay holds the origin's handshake reply past the limit that
    proxy.config.ssl.handshake_timeout_in sets for client handshakes, then sends it in two parts.
    The origin handshake still completes, as it is bounded by the connect timeout.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param session: "shared" for a request that may share its origin connection, or "private"
        for one whose connection the transaction opens itself.
    :param handshake: "prompt" for an origin that replies at once, or "delayed" for one whose
        handshake reply arrives after the client handshake limit.
    """

    origin = services.origin("origin", ssl=True)
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: www.example.com\r\nContent-Length: 0\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nServer: microserver\r\nContent-Length: 0\r\n\r\n"},
    )
    origin_port = origin.https_port
    if handshake == "delayed":
        origin_port = services.allocate_port()
        relay = services.process(
            "relay",
            [
                sys.executable,
                Path(__file__).with_name("delaying_relay.py"),
                str(origin_port),
                str(origin.https_port),
                str(RELAY_DELAY),
            ],
            ready_port=origin_port,
        )
    ats = ats_factory.create("ts")
    ats.remap_config.add_line(f"map / https://127.0.0.1:{origin_port}/")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_ss",
            "proxy.config.http.connect_attempts_timeout": 5,
            "proxy.config.http.connect_attempts_max_retries": 0,
            "proxy.config.ssl.client.verify.server.policy": "DISABLED",
            "proxy.config.ssl.handshake_timeout_in": 1,
        }
    )
    origin.start()
    if handshake == "delayed":
        relay.start()
    ats.start()

    headers = {"Host": "www.example.com"}
    if session == "private":
        headers["Authorization"] = "Basic dGVzdDp0ZXN0"
    started = time.monotonic()
    result = curl.get(ats, "/", headers=headers, options="-vs")
    elapsed = time.monotonic() - started
    ats.stop()
    log = ats.traffic_out.read_text(errors="replace")

    assert result.returncode == 0, result.output
    assert "HTTP/1.1 200" in result.stderr, result.output
    assert (QUEUED in log) == (session == "shared"), "the request should take the connection path the case names"
    assert (PRIVATE in log) == (session == "private"), "the Authorization header should make the session private"
    if handshake == "delayed":
        assert elapsed >= RELAY_DELAY, "the origin handshake should have waited past the client handshake limit"
