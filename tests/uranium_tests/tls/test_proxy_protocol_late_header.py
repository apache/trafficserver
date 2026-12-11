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

from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, OriginServer, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
HOST = "late.proxy.protocol.test"
PROXY_SRC_IP = "192.0.2.7"
PROXY_SRC_PORT = 60123

# Seconds the client waits after connecting before it sends the PROXY header.
# This must exceed DEFER_ACCEPT_SECONDS so that Linux hands the connection to
# ATS before any data arrives.
CLIENT_DELAY_SECONDS = 3

# With the Linux default of 45 seconds, the kernel holds the connection until
# the client's data arrives, so ATS's first read would always have data.
DEFER_ACCEPT_SECONDS = 1


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve the request that follows the PROXY header and TLS handshake.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": f"GET /proxy_protocol HTTP/1.1\r\nHost: {HOST}\r\nConnection: close\r\n\r\n", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": "ok"},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer) -> ATS:
    """Enable a PROXY-protocol TLS listener with a short deferred accept.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param _origin: Test-local origin configured by the test.
    """

    ats = ats_factory.create(
        "ts",
        enable_tls=True,
        enable_cache=False,
        enable_proxy_protocol=True,
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}/")
    ats.records.update(
        {
            "proxy.config.net.defer_accept": DEFER_ACCEPT_SECONDS,
            "proxy.config.http.proxy_protocol_allowlist": "127.0.0.1",
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "proxyprotocol|ssl",
        }
    )
    return ats


def configure_client(services: ServiceFactory, *, _ats: ATS, _origin: OriginServer, _protocol_version: int) -> ProcessService:
    """Configure a client that sends the PROXY header well after connecting.

    ATS reads a new connection as soon as it accepts it. On macOS that is
    before any data arrives. On Linux, deferred accept holds the connection
    until data arrives or the defer timeout expires, and the delay outlasts
    that timeout. Either way, ATS's first read comes back empty.

    :param services: Factory owning support services and their cleanup.
    :param _ats: Test-local ats configured by the test.
    :param _origin: Test-local origin configured by the test.
    :param _protocol_version: PROXY protocol version the client sends.
    """

    arguments: list[str | Path] = [
        sys.executable,
        TEST_DIRECTORY / "proxy_protocol_client.py",
        "127.0.0.1",
        str(_ats.proxy_protocol_https_port),
        HOST,
        PROXY_SRC_IP,
        "127.0.0.1",
        str(PROXY_SRC_PORT),
        str(_origin.port),
        str(_protocol_version),
        "--https",
        "--delay",
        str(CLIENT_DELAY_SECONDS),
    ]
    return services.process("client", arguments)


@pytest.mark.parametrize("protocol_version", [1, 2])
def test_proxy_protocol_late_header(protocol_version: int, ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A PROXY header arriving after ATS's first handshake read is still parsed.

    :param protocol_version: PROXY protocol version the client sends.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin)
    _client = configure_client(services, _ats=_ats, _origin=_origin, _protocol_version=protocol_version)

    _origin.start()
    _ats.start()
    result = _client.run(timeout=15)
    assert result.returncode == 0, result.output
    assert "HTTP/1.1 200 OK" in result.output, result.output

    traffic_out = _ats.traffic_out.read_text(errors="replace")
    assert f"ssl proxy protocol v{protocol_version} header parsed: src=[{PROXY_SRC_IP}:{PROXY_SRC_PORT}]" in traffic_out, (
        traffic_out
    )
    assert "Proxy Protocol header was not present" not in traffic_out, traffic_out
