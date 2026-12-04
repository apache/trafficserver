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
"""Verify a PROXY header that arrives after the TLS accept is still parsed."""

from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATSFactory, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
HOST = "delayed.proxy.protocol.test"
PROXY_SRC_IP = "10.1.2.3"
PROXY_SRC_PORT = 60123


@pytest.mark.parametrize("protocol_version", [1, 2])
def test_proxy_protocol_delayed_header(protocol_version: int, ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """ATS parses a PROXY header that arrives after its first TLS read.

    With deferred accept enabled, ATS reads from a connection as soon as it
    accepts it, expecting data to be waiting. The kernel still hands over a
    connection with no data once the defer timeout expires, which the client
    forces by waiting before it sends the PROXY header. That first read gets
    EAGAIN. ATS must still parse the PROXY header when it arrives rather than
    pass it to OpenSSL as the start of the CLIENT_HELLO.

    :param protocol_version: PROXY protocol version the client sends.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    origin = services.origin("origin")
    origin.add_response(
        {"headers": f"GET /proxy_protocol HTTP/1.1\r\nHost: {HOST}\r\nConnection: close\r\n\r\n", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": "ok"},
    )

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False, enable_proxy_protocol=True)
    ats.add_default_ssl_files()
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
    ats.records.update(
        {
            "proxy.config.net.defer_accept": 1,
            "proxy.config.http.proxy_protocol_allowlist": "127.0.0.1",
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "proxyprotocol|ssl",
        }
    )

    client = services.process(
        "client",
        [
            sys.executable,
            TEST_DIRECTORY / "proxy_protocol_client.py",
            "127.0.0.1",
            str(ats.proxy_protocol_https_port),
            HOST,
            PROXY_SRC_IP,
            "127.0.0.1",
            str(PROXY_SRC_PORT),
            str(ats.proxy_protocol_https_port),
            str(protocol_version),
            "--https",
            "--delay",
            "3",
        ],
    )

    origin.start()
    ats.start()
    result = client.run(timeout=15)
    assert result.returncode == 0, result.output
    assert "HTTP/1.1 200 OK" in result.output, result.output

    traffic_out = ats.traffic_out.read_text(errors="replace")
    assert f"ssl proxy protocol v{protocol_version} header parsed: src=[{PROXY_SRC_IP}:{PROXY_SRC_PORT}]" in traffic_out, (
        traffic_out
    )
    assert "Proxy Protocol header was not present" not in traffic_out, traffic_out
