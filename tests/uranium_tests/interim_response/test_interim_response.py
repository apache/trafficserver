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

import shlex
from pathlib import Path
import os
import re
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, DNSServer, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
TOOLS_DIRECTORY = TEST_DIRECTORY.parents[1] / "tools"

# Each case is a name, the curl arguments and the URL scheme.
PROTOCOL_CASES = (
    ("HTTP", ("--http1.1",), "http"),
    ("HTTPS", ("--insecure", "--http1.1"), "https"),
    ("HTTP2", ("--insecure", "--http2"), "https"),
)


def server_environment() -> dict[str, str]:
    """Expose the shared HTTP helper module to the custom origin."""

    environment = os.environ.copy()
    environment["PYTHONPATH"] = str(TOOLS_DIRECTORY)
    return environment


def configure_server(name: str, status: int, services: ServiceFactory) -> tuple[ProcessService, int]:
    """Create a one-shot origin that sends one interim response before the 200 OK.

    :param name: Name of the service.
    :param status: The interim status code that the origin sends.
    :param services: Factory owning support services and their cleanup.
    """

    port = services.allocate_port()
    server = services.process(
        name,
        (sys.executable, TEST_DIRECTORY / "interim_response_server.py", "127.0.0.1", str(port), "--status", str(status)),
        environment=server_environment(),
        ready_port=port,
    )
    return server, port


def configure_ats(name: str, scheme: str, enable_quic: bool, server_port: int, ats_factory: ATSFactory, dns: DNSServer) -> ATS:
    """Create one ATS instance that maps each request to the origin.

    :param name: Name of the ATS instance.
    :param scheme: URL scheme that the client uses.
    :param enable_quic: Open the UDP listener for HTTP/3.
    :param server_port: Allocated server listener port number.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param dns: The DNS server that resolves the origin name.
    """

    ats = ats_factory.create(name, enable_tls=scheme == "https", enable_quic=enable_quic)
    if scheme == "https":
        ats.add_default_ssl_files()
    ats.remap_config.add_line(f"map / http://backend.server.com:{server_port}")
    ats.records.update(
        {
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http",
        }
    )
    return ats


@pytest.mark.parametrize("status", (102, 199))
def test_interim_response(status: int, ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """ATS delivers the final 200 after an interim response that is not 100 or 103.

    :param status: The interim status code that the origin sends.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    dns = services.dns("dns", default="127.0.0.1")
    dns.start()

    cases = PROTOCOL_CASES
    if ats_factory.has_feature("TS_USE_QUIC") and curl.supports("http3"):
        # Without --http3-only, curl can use HTTP/2 when the QUIC connection fails.
        cases += (("HTTP3", ("--insecure", "--http3-only"), "https"),)
    if curl.uses_uds:
        # The Unix socket listener is a clear-text stream socket, so it cannot carry the TLS or QUIC cases.
        cases = tuple(case for case in cases if case[2] == "http")

    for name, curl_arguments, scheme in cases:
        server, server_port = configure_server(f"server_{name}", status, services)
        ats = configure_ats(f"ts_{name}", scheme, name == "HTTP3", server_port, ats_factory, dns)
        server.start()
        ats.start()
        port = ats.https_port if scheme == "https" else ats.http_port
        # Without the final response, curl waits. The limit makes that a failure.
        result = curl.run_for(
            ats,
            (
                f"--verbose --max-time 10 {shlex.join(curl_arguments)} --resolve 'server.com:{port}:127.0.0.1' --header "
                f"'Host: server.com' '{scheme}://server.com:{port}/{name}'"
            ),
        )
        assert result.returncode == 0, result.output
        assert re.search(r"HTTP/.* 200", result.output), result.output
        assert "10bytebody" in result.output
        server.wait(timeout=10)
