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
"""Unavailable-server retry parity between parent.config and strategies.yaml (502/503)."""

import re
from pathlib import Path

import pytest
from tools.uranium.services import ATS, ATSFactory, DNSServer, ServiceFactory, VerifierServer, wait_for_file_lines

REPLAY_DIR = Path(__file__).parent / "replays"
PRIMARY_REPLAY = REPLAY_DIR / "strategies_retry_primary.replay.yaml"
CLIENT_REPLAY = REPLAY_DIR / "strategies_retry_unavailable.replay.yaml"


def _strategies_yaml(primary_port: int, secondary_port: int) -> str:
    """Build strategies.yaml entries for 502/503 GET retries and the POST markdown check.

    :param primary_port: Listening HTTP port of the primary parent server.
    :param secondary_port: Listening HTTP port of the secondary parent server.
    """
    lines = [
        "groups:",
        "  - &primary_only",
        "    - host: primary-post.test",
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
    use_strategies: bool,
) -> ATS:
    """Configure ATS with parent.config or strategies.yaml 502/503 retry rules.

    When ``use_strategies`` is true, also configures the single-parent ``retry-post`` route.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param dns: Local DNS server resolving test parent hostnames.
    :param primary: Primary parent Proxy Verifier server returning 502/503 responses.
    :param secondary: Secondary parent Proxy Verifier server returning 200 responses.
    :param use_strategies: Use ``strategies.yaml`` when true, otherwise ``parent.config``.
    """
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
        }
    )
    if use_strategies:
        ats.records.update({"proxy.config.url_remap.strategies.filename": "strategies.yaml"})
        ats.write_config_file("strategies.yaml", _strategies_yaml(primary.http_port, secondary.http_port))
        ats.remap_config.add_lines(
            [
                "map http://retry-post.test/ http://origin-post.test/ @strategy=retry-post",
                "map http://retry-502.test/ http://origin-502.test/ @strategy=retry-502",
                "map http://retry-503.test/ http://origin-503.test/ @strategy=retry-503",
            ]
        )
    else:
        ats.remap_config.add_lines(
            [
                "map http://retry-502.test/ http://origin-502.test/",
                "map http://retry-503.test/ http://origin-503.test/",
            ]
        )
        retry_opts = (
            "round_robin=false go_direct=false parent_is_proxy=true "
            'parent_retry=unavailable_server_retry unavailable_server_retry_responses="502,503"'
        )
        ats.parent_config.add_lines(
            [
                (
                    f'dest_domain=origin-502.test parent="primary-502.test:{primary.http_port}|1.0; '
                    f'secondary.test:{secondary.http_port}|1.0" {retry_opts}'
                ),
                (
                    f'dest_domain=origin-503.test parent="primary-503.test:{primary.http_port}|1.0; '
                    f'secondary.test:{secondary.http_port}|1.0" {retry_opts}'
                ),
            ]
        )
    return ats


def _assert_diags_markdown(ats: ATS, *, expected_down: tuple[str, ...]) -> None:
    """Verify parent markdown state in ATS diags.log.

    :param ats: Traffic Server instance whose diagnostics log is checked.
    :param expected_down: Parent hostnames expected to appear as marked down.
    """
    diags = ats.diags_log.read_text(errors="replace")
    if not expected_down:
        assert "marked down" not in diags
        assert "marked as down" not in diags
        return
    for host in expected_down:
        assert re.search(rf"http parent proxy {re.escape(host)}(?::\d+)? marked down", diags), diags


@pytest.mark.parametrize("use_strategies", [False, True], ids=["parent_config", "strategies"])
def test_strategies_unavailable_server_retry(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    use_strategies: bool,
) -> None:
    """Both parent.config and strategies.yaml retry 502/503 GETs and mark failing primaries down.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for DNS and Proxy Verifier services.
    :param use_strategies: Use ``strategies.yaml`` when true, otherwise ``parent.config``.
    """
    dns = services.dns("dns", default="127.0.0.1")
    primary = services.verifier_server("parent-primary", PRIMARY_REPLAY)
    secondary = services.verifier_server("parent-secondary", CLIENT_REPLAY)
    ats = configure_ats(
        ats_factory,
        dns=dns,
        primary=primary,
        secondary=secondary,
        use_strategies=use_strategies,
    )

    dns.start()
    primary.start()
    secondary.start()
    ats.start()

    if use_strategies:
        # Non-retryable POST getting 502 must not mark primary-502.test down
        # (parent_retry_non_retryable_post.test.yaml covers parent.config).
        post_client = services.verifier_client(
            "client-post",
            CLIENT_REPLAY,
            http_ports=[ats.http_port],
            keys=["post-502"],
        )
        post_result = post_client.run()
        assert post_result.returncode == 0, post_result.output
        assert "with key post-502:" in primary.output
        _assert_diags_markdown(ats, expected_down=())
        wait_for_file_lines(
            ats.traffic_out,
            r"skipping parent markdown for unavailable_server retry because request is not retryable",
            1,
        )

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

    _assert_diags_markdown(ats, expected_down=("primary-502.test", "primary-503.test"))
