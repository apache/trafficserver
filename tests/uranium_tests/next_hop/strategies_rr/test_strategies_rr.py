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

from tools.uranium.services import ATS, ATSFactory, Curl, DNSServer, OriginServer, ServiceFactory

NUM_PARENTS = 3
NUM_REQUESTS = 6


def configure_parents(services: ServiceFactory, dns: DNSServer) -> list[OriginServer]:
    """Create parent origins that return their own name as the response body.

    :param services: Factory owning support services and their cleanup.
    :param dns: DNS server resolving parent hostnames to loopback.
    """

    parents = []
    for index in range(NUM_PARENTS):
        name = f"p{index}"
        origin = services.origin(name)
        body = f"{name}\n"
        origin.add_response(
            {"headers": "GET /obj HTTP/1.1\r\nHost: not_used\r\n\r\n"},
            {
                "headers": f"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: {len(body)}\r\n\r\n",
                "body": body,
            },
        )
        dns.add_records({name: ["127.0.0.1"]})
        parents.append(origin)
    return parents


def configure_ats(ats_factory: ATSFactory, *, dns: DNSServer, parents: list[OriginServer]) -> ATS:
    """Configure rr_strict and rr_ip strategies over the same parent group.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param dns: DNS server resolving parent hostnames.
    :param parents: Origin servers acting as next-hop parents.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|dns|parent|next_hop",
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.http.uncacheable_requests_bypass_parent": 0,
            "proxy.config.http.no_dns_just_forward_to_parent": 1,
            "proxy.config.http.parent_proxy.mark_down_hostdb": 0,
            "proxy.config.http.parent_proxy.self_detect": 0,
        }
    )
    groups = ["groups:", "  - &g1"]
    for index, parent in enumerate(parents):
        groups.extend(
            (
                f"    - host: p{index}",
                "      protocol:",
                "        - scheme: http",
                f"          port: {parent.port}",
                "      weight: 1.0",
            )
        )
    strategies = (
        "strategies:\n"
        "  - strategy: rr-strict-strategy\n"
        "    policy: rr_strict\n"
        "    go_direct: false\n"
        "    parent_is_proxy: false\n"
        "    ignore_self_detect: true\n"
        "    groups:\n"
        "      - *g1\n"
        "    scheme: http\n"
        "  - strategy: rr-ip-strategy\n"
        "    policy: rr_ip\n"
        "    go_direct: false\n"
        "    parent_is_proxy: false\n"
        "    ignore_self_detect: true\n"
        "    groups:\n"
        "      - *g1\n"
        "    scheme: http\n"
    )
    ats.write_config_file("strategies.yaml", "\n".join(groups) + "\n" + strategies)
    ats.remap_config.add_lines(
        (
            "map http://rr-strict.test/ http://not_used/ @strategy=rr-strict-strategy",
            "map http://rr-ip.test/ http://not_used/ @strategy=rr-ip-strategy",
        )
    )
    return ats


def send_requests(ats: ATS, curl: Curl, host: str, options: str = "-s") -> list[str]:
    """Send sequential GET requests for a strategy host and collect bodies.

    :param ats: Running Traffic Server instance under test.
    :param curl: Transport-aware curl command runner.
    :param host: Host header selecting the strategy remap rule.
    :param options: Additional curl command options.
    """

    bodies = []
    for _ in range(NUM_REQUESTS):
        result = curl.get(ats, "/obj", headers={"Host": host}, options=options)
        assert result.returncode == 0, result.output
        bodies.append(result.stdout.strip())
    return bodies


def test_strategies_round_robin(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """rr_strict cycles through parents and rr_ip sticks to one parent per client IP.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    dns = services.dns("dns")
    parents = configure_parents(services, dns)
    ats = configure_ats(ats_factory, dns=dns, parents=parents)

    dns.start()
    for parent in parents:
        parent.start()
    ats.start()

    strict_bodies = send_requests(ats, curl, "rr-strict.test")
    assert strict_bodies == [f"p{i % NUM_PARENTS}" for i in range(NUM_REQUESTS)], strict_bodies

    # 127.0.0.1 hashes to 0x7F000001 % 3 == 2 (p2); AF_UNIX under --curl-uds hashes to 0 (p0).
    ip_options = "-s" if curl.uses_uds else "-s --ipv4"
    expected_ip_parent = "p0" if curl.uses_uds else "p2"
    ip_bodies = send_requests(ats, curl, "rr-ip.test", options=ip_options)
    assert ip_bodies == [expected_ip_parent] * NUM_REQUESTS, ip_bodies
