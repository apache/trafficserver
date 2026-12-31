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
from textwrap import dedent

from dnslib.server import DNSLogger, DNSServer
from dnslib.zoneresolver import ZoneResolver
from tools.uranium.services import ATSFactory, Curl, ServiceFactory


def test_dns_srv(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Honor the SRV target port and fall back to address lookup when no SRV record exists.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    direct = services.origin("direct")
    target = services.origin("srv-target")
    for origin, marker in ((direct, "direct"), (target, "srv-target")):
        origin.add_response(
            {"headers": "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"},
            {"headers": f"HTTP/1.1 200 OK\r\nX-Test-Origin: {marker}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"},
        )
        origin.start()

    # The first remap needs both the SRV target hostname and its port.
    # The second has only an address record and uses the remap's port.
    zone = dedent(f"""
        _http._tcp.with-srv.example.test. 60 IN SRV 0 0 {target.port} target.example.test.
        without-srv.example.test.        60 IN A   127.0.0.1
        target.example.test.             60 IN A   127.0.0.1
    """)
    dns_port = services.allocate_port(socket.SOCK_DGRAM)
    # microDNS's zone format accepts IP addresses only.
    dns = DNSServer(ZoneResolver(zone), address="127.0.0.1", port=dns_port, logger=DNSLogger("error"))
    dns.start_thread()
    try:
        ats = ats_factory.create("ts", enable_cache=False)
        ats.records.update(
            {
                "proxy.config.srv_enabled": 1,
                "proxy.config.dns.nameservers": f"127.0.0.1:{dns_port}",
                "proxy.config.dns.resolv_conf": "NULL",
            }
        )
        ats.remap_config.add_line(f"map /srv/ http://with-srv.example.test:{direct.port}/")
        ats.remap_config.add_line(f"map /fallback/ http://without-srv.example.test:{direct.port}/")
        ats.start()

        for path, expected_origin in (("/srv/", "srv-target"), ("/fallback/", "direct")):
            result = curl.get(ats, path, options="--include --fail", timeout=10)
            assert result.returncode == 0, result.output
            assert f"X-Test-Origin: {expected_origin}" in result.output, result.output
    finally:
        dns.stop()
        dns.server.server_close()
