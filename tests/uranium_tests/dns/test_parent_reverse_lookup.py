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

import socket
from collections.abc import Iterator

import pytest
from dnslib.server import DNSServer, DNSLogger
from dnslib.zoneresolver import ZoneResolver

from tools.uranium.services import ATSFactory, Curl, ServiceFactory


@pytest.fixture
def reverse_dns(services: ServiceFactory) -> Iterator[int]:
    """Serve a PTR for the IP literal used in the parent-only scenarios.

    :param services: Factory that reserves an available UDP port.
    """
    port = services.allocate_port(socket.SOCK_DGRAM)
    resolver = ZoneResolver("2.0.0.127.in-addr.arpa. 60 IN PTR ptr-origin.example.")
    server = DNSServer(resolver, address="127.0.0.1", port=port, logger=DNSLogger(log="-request,-reply,-truncated,-error"))
    server.start_thread()
    try:
        yield port
    finally:
        server.stop()
        server.server.server_close()


@pytest.mark.parametrize(
    "skip_dns, revalidate, use_parent, lookups, upgrade",
    [
        pytest.param(True, False, False, 1, False, id="fresh"),
        pytest.param(False, False, False, 2, False, id="force-dns"),
        pytest.param(True, True, False, 2, False, id="revalidate"),
        pytest.param(True, False, True, 1, False, id="via-parent"),
        pytest.param(True, True, True, 2, False, id="revalidate-via-parent"),
        pytest.param(True, False, True, 2, True, id="skip-cache-via-parent"),
    ],
)
def test_parent_reverse_lookup(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    curl: Curl,
    reverse_dns: int,
    skip_dns: bool,
    revalidate: bool,
    use_parent: bool,
    lookups: int,
    upgrade: bool,
) -> None:
    """Parent host rules need a PTR lookup before upstream selection.

    :param ats_factory: Factory for the Traffic Server instance.
    :param services: Factory for origin and DNS services.
    :param curl: HTTP client used for the requests.
    :param reverse_dns: Port of the PTR-capable DNS fixture.
    :param skip_dns: Whether a fresh cache hit may skip DNS.
    :param revalidate: Whether to force the cached response to be refreshed.
    :param use_parent: Whether only the PTR-selected parent can serve the request.
    :param lookups: Expected number of reverse lookup actions after two requests.
    :param upgrade: Whether an upgrade request skips the cache lookup.
    """
    origin = services.origin("origin", lookup_key="{PATH}{%X-Request-Id}")
    for request_id, body in (("first", "ok"), ("second", "refreshed")):
        origin.add_response(
            {"headers": f"GET /item HTTP/1.1\r\nHost: example.com\r\nX-Request-Id: {request_id}\r\n\r\n", "body": ""},
            {
                "headers": f"HTTP/1.1 200 OK\r\nCache-Control: public, max-age=3600, must-revalidate\r\nContent-Length: {len(body)}\r\n\r\n",
                "body": body,
            },
        )
    dns = None if use_parent else services.dns("dns")
    dns_port = reverse_dns if use_parent else dns.port
    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_seq|http_trans",
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns_port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.http.doc_in_cache_skip_dns": int(skip_dns),
            "proxy.config.http.cache.ignore_client_no_cache": 0,
        }
    )
    if use_parent:
        # Only the parent can answer this request.
        if upgrade:
            ats.remap_config.add_line("map ws://example.com/ ws://127.0.0.2:1/")
        else:
            ats.remap_config.add_line("map / http://127.0.0.2:1/")
        ats.parent_config.add_line(
            f'dest_domain=ptr-origin.example parent="127.0.0.1:{origin.port}" go_direct=false parent_is_proxy=false'
        )
    else:
        ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
        ats.parent_config.add_line('dest_domain=unrelated.example parent="parent.example:8080"')
    if dns is not None:
        dns.start()
    origin.start()
    ats.start()

    def fetch(request_id: str, body: str, refresh: bool = False) -> int:
        """Check the response and the cumulative number of reverse lookups.

        :param request_id: Selects an origin response without changing the cache key.
        :param body: Expected response body.
        :param refresh: Whether to send a Cache-Control revalidation request.
        """
        headers = {"Host": "example.com", "X-Request-Id": request_id}
        if refresh:
            headers["Cache-Control"] = "no-cache"
        if upgrade:
            headers.update(
                {
                    "Connection": "Upgrade",
                    "Upgrade": "websocket",
                    "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ==",
                    "Sec-WebSocket-Version": "13",
                }
            )
        result = curl.get(ats, "/item", headers=headers, options="-fsS --http1.1")
        assert result.returncode == 0, result.output
        assert result.stdout == body
        # HttpSM::do_hostdb_reverse_lookup emits this line for each reverse lookup action.
        return ats.traffic_out.read_text(errors="replace").count("Doing reverse DNS Lookup")

    assert fetch("first", "ok") == 1
    if not revalidate and not upgrade:
        origin.stop()
    assert fetch("second", "refreshed" if revalidate or upgrade else "ok", revalidate) == lookups
    log = ats.traffic_out.read_text(errors="replace")
    if revalidate:
        assert log.count("Revalidate document with server") == 1
    if upgrade:
        assert log.count("Will NOT do cache lookup.") == 2
        assert log.count("DNS_REVERSE_LOOKUP; LookupSkipOpenServer") == 2
