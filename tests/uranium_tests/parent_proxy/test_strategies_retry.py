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
"""Unavailable-server retry behavior (markdown_codes 502 and 503) in strategies.yaml."""

from pathlib import Path

from tools.uranium.services import ATS, ATSFactory, DNSServer, ServiceFactory, VerifierServer

REPLAY_DIR = Path(__file__).parent / "replays"
PRIMARY_REPLAY = REPLAY_DIR / "strategies_retry_primary.replay.yaml"
CLIENT_REPLAY = REPLAY_DIR / "strategies_retry_unavailable.replay.yaml"


def _strategies_yaml(primary_port: int, secondary_port: int) -> str:
    """Build strategies.yaml entries for 502 and 503 unavailable-server retries."""
    lines = [
        "groups:",
        "  - &primary_only",
        "    - host: primary-502.test",
        "      protocol:",
        "        - scheme: http",
        f"          port: {primary_port}",
        "  - &group_502",
        "    - host: primary-502.test",
        "      protocol:",
        "        - scheme: http",
        f"          port: {primary_port}",
        "    - host: secondary.test",
        "      protocol:",
        "        - scheme: http",
        f"          port: {secondary_port}",
        "  - &group_503",
        "    - host: primary-503.test",
        "      protocol:",
        "        - scheme: http",
        f"          port: {primary_port}",
        "    - host: secondary.test",
        "      protocol:",
        "        - scheme: http",
        f"          port: {secondary_port}",
        "strategies:",
    ]
    for name, group in (("retry-post", "primary_only"), ("retry-502", "group_502"), ("retry-503", "group_503")):
        lines.extend(
            [
                f"  - strategy: {name}",
                "    policy: first_live",
                "    scheme: http",
                "    go_direct: false",
                "    parent_is_proxy: true",
                "    failover:",
                "      ring_mode: exhaust_ring",
                "      markdown_codes: [502, 503]",
                "      health_check:",
                "        - passive",
                "    groups:",
                f"      - *{group}",
            ]
        )
    return "\n".join(lines) + "\n"


def configure_ats(
    ats_factory: ATSFactory,
    *,
    dns: DNSServer,
    primary: VerifierServer,
    secondary: VerifierServer,
) -> ATS:
    """Configure ATS with strategies.yaml markdown_codes [502, 503]."""
    ats = ats_factory.create("ts", enable_cache=False)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_trans|next_hop|parent_select",
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.http.parent_proxy.fail_threshold": 1,
            "proxy.config.http.parent_proxy.retry_time": 60,
            "proxy.config.http.parent_proxy.self_detect": 0,
            "proxy.config.http.uncacheable_requests_bypass_parent": 0,
            "proxy.config.url_remap.strategies.filename": "strategies.yaml",
        }
    )
    ats.write_config_file("strategies.yaml", _strategies_yaml(primary.http_port, secondary.http_port))
    ats.remap_config.add_lines(
        [
            "map http://retry-post.test/ http://origin.test/ @strategy=retry-post",
            "map http://retry-502.test/ http://origin.test/ @strategy=retry-502",
            "map http://retry-503.test/ http://origin.test/ @strategy=retry-503",
        ]
    )
    return ats


def test_strategies_unavailable_server_retry(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """strategies.yaml retries 502/503 GETs, marks primary down, and skips markdown on POST."""
    dns = services.dns("dns", default="127.0.0.1")
    primary = services.verifier_server("parent-primary", PRIMARY_REPLAY)
    secondary = services.verifier_server("parent-secondary", CLIENT_REPLAY)
    ats = configure_ats(ats_factory, dns=dns, primary=primary, secondary=secondary)

    dns.start()
    primary.start()
    secondary.start()
    ats.start()

    # Non-retryable POST getting 502 must not mark primary-502.test down.
    post_client = services.verifier_client(
        "client-post",
        CLIENT_REPLAY,
        http_ports=[ats.http_port],
        keys=["post-502"],
    )
    post_result = post_client.run()
    assert post_result.returncode == 0, post_result.output
    assert "with key post-502:" in primary.output
    assert "post-502" not in secondary.output
    diags = ats.diags_log.read_text(errors="replace")
    assert "marked down" not in diags
    assert "marked as down" not in diags

    # Retryable GETs getting 502 and 503 fail over to secondary, mark primary down,
    # and skip primary on follow-up requests.
    get_client = services.verifier_client(
        "client-get",
        CLIENT_REPLAY,
        http_ports=[ats.http_port],
        keys=["get-502", "after-down-502", "get-503", "after-down-503"],
    )
    get_result = get_client.run()
    assert get_result.returncode == 0, get_result.output

    assert "with key get-502:" in primary.output
    assert "with key get-503:" in primary.output
    assert "after-down-502" not in primary.output
    assert "after-down-503" not in primary.output
    for key in ("get-502", "after-down-502", "get-503", "after-down-503"):
        assert f"with key {key}:" in secondary.output

    diags = ats.diags_log.read_text(errors="replace")
    assert "http parent proxy primary-502.test marked down" in diags
    assert "http parent proxy primary-503.test marked down" in diags
