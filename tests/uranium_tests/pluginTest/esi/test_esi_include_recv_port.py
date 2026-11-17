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
"""Verify an ESI include does not match unix domain socket receive-port rules.

An ESI include is fetched by an internal request on a plugin virtual
connection, which has no receiving port. Only a request that arrived on a
unix domain socket listener may match a ``map_with_recv_port http+unix://``
rule, so the include must use the ordinary TCP mapping for the same host.
"""

import pytest
from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory, wait_for_file_lines

INCLUDE_HOST = "include.example.com"
PAGE_BODY = f'<html><body>[<esi:include src="http://{INCLUDE_HOST}/fragment"/>]</body></html>\n'
TCP_FRAGMENT = "tcp-mapped-fragment"
UDS_FRAGMENT = "uds-only-fragment"


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve the ESI page and one fragment for each mapping.

    The TCP rule maps to ``/tcp/`` and the unix rule maps to ``/uds/``, so the
    origin path a request reaches names the rule that matched it.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    for prefix in ("tcp", "uds"):
        origin.add_response(
            {"headers": f"GET /{prefix}/page HTTP/1.1\r\nHost: {INCLUDE_HOST}\r\nContent-Length: 0\r\n\r\n"},
            {
                "headers": (
                    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nX-Esi: 1\r\nConnection: close\r\n"
                    f"Content-Length: {len(PAGE_BODY)}\r\nCache-Control: no-store\r\n\r\n"
                ),
                "body": PAGE_BODY,
            },
        )
        origin.add_response(
            {"headers": f"GET /{prefix}/listener HTTP/1.1\r\nHost: {INCLUDE_HOST}\r\nContent-Length: 0\r\n\r\n"},
            {
                "headers": (
                    "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\n"
                    f"Content-Length: {len(prefix)}\r\nCache-Control: no-store\r\n\r\n"
                ),
                "body": prefix,
            },
        )
    for prefix, body in (("tcp", TCP_FRAGMENT), ("uds", UDS_FRAGMENT)):
        origin.add_response(
            {"headers": f"GET /{prefix}/fragment HTTP/1.1\r\nHost: {INCLUDE_HOST}\r\nContent-Length: 0\r\n\r\n"},
            {
                "headers": (
                    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n"
                    f"Content-Length: {len(body)}\r\nCache-Control: no-store\r\n\r\n"
                ),
                "body": body,
            },
        )
    return origin


def configure_ats(ats_factory: ATSFactory, origin: OriginServer) -> ATS:
    """Listen on TCP and a unix socket, with a unix-only rule for the include host.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Origin that serves the page and the fragments.
    """

    ats = ats_factory.create("ats")
    if not ats.plugin_exists("esi.so"):
        pytest.skip("esi.so is not installed")
    ats.records.update(
        {
            "proxy.config.http.server_ports": f"{ats.http_port} {ats.uds_path}",
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "url_rewrite|plugin_esi",
        }
    )
    ats.remap_config.add_lines(
        [
            f"map http://{INCLUDE_HOST}/ http://127.0.0.1:{origin.port}/tcp/",
            f"map_with_recv_port http+unix://{INCLUDE_HOST}/ http://127.0.0.1:{origin.port}/uds/",
        ]
    )
    ats.plugin_config.add_line("esi.so")
    return ats


def test_esi_include_recv_port(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """An ESI include fetched for a TCP client uses the TCP mapping.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin)
    origin.start()
    ats.start()

    tcp = Curl(ats_factory.run_directory, use_uds=False)
    uds = Curl(ats_factory.run_directory, use_uds=True)
    headers = {"Host": INCLUDE_HOST}

    # The include is fetched by an internal request whichever listener the
    # page arrived on, so it must use the TCP rule both times. The page itself
    # uses the rule for its own listener.
    for client in (tcp, uds):
        result = client.get(ats, "/page", headers=headers, options="--verbose")
        assert result.returncode == 0, result.output
        assert "< HTTP/1.1 200 OK" in result.stderr, result.output
        assert "esi:include" not in result.stdout, f"the include was not processed:\n{result.output}"
        assert UDS_FRAGMENT not in result.stdout, f"the include matched the unix socket rule:\n{result.output}"
        assert f"[{TCP_FRAGMENT}]" in result.stdout, result.output

    # Both internal include requests reached the receive-port lookup without a
    # receiving port. Without this, the assertions above could pass because
    # the includes never went through that lookup at all.
    wait_for_file_lines(ats.traffic_out, r"forward mappings with recv port found; Using recv port 0$", 2)

    # A request that really arrives on the unix socket listener still matches
    # the unix rule, and a TCP request still does not.
    result = uds.get(ats, "/listener", headers=headers, options="--verbose")
    assert result.returncode == 0, result.output
    assert result.stdout == "uds", result.output
    result = tcp.get(ats, "/listener", headers=headers, options="--verbose")
    assert result.returncode == 0, result.output
    assert result.stdout == "tcp", result.output
