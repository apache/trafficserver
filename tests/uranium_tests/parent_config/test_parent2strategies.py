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
"""tools/parent2strategies converts parent.config into strategies that pick the same next hop.

Two front proxies share the same named parents and origin: one runs the
original parent.config, the other an empty parent.config plus the converter's
strategies.yaml, remap.config and header_rewrite rules.  Every request must be
answered by the same server through both.
"""

import subprocess
import sys
from pathlib import Path

import pytest
from tools.uranium.services import ATS, ATSFactory, Curl, DNSServer, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
CONVERTER = TEST_DIRECTORY.parents[2] / "tools" / "parent2strategies" / "parent2strategies.py"

PARENT_NAMES = ("p0", "p1", "p2", "p3")
FRONT_HOSTS = ("first.test", "hash.test", "direct.test")
HASH_PATHS = [f"/obj{index}?v={index * 7}" for index in range(40)]

# url_regex and method lines come before the lines they shadow, so the
# converted rules need header_rewrite to stay equivalent.  hash.test keeps
# parent.config's default qstring=consider, which the strategy must reproduce.
PARENT_CONFIG = """\
url_regex=special parent="p3:{p3}" go_direct=false
dest_host=first.test method=post parent="p2:{p2}" go_direct=false
dest_host=first.test parent="p1:{p1}, p2:{p2}" go_direct=false
dest_domain=hash.test parent="p0:{p0}|1, p1:{p1}|2, p2:{p2}|1" round_robin=consistent_hash go_direct=false
dest_host=direct.test go_direct=true
"""


def start_named_server(services: ServiceFactory, name: str) -> tuple[ProcessService, int]:
    """Start a server that answers with its name and return it with its port.

    :param services: Factory owning support services and their cleanup.
    :param name: Body every response carries.
    """

    port = services.allocate_port()
    server = services.process(name, [sys.executable, TEST_DIRECTORY / "named_server.py", str(port), name], ready_port=port)
    server.start()
    return server, port


def remap_lines(origin_port: int) -> list[str]:
    """Map every front host to itself on the origin's port.

    :param origin_port: Port of the origin that direct requests reach.
    """

    return [f"map http://{host}/ http://{host}:{origin_port}/" for host in FRONT_HOSTS]


def convert(tmp_path: Path, parent_config: str, remap_config: str) -> tuple[str, str, dict[str, str]]:
    """Run the converter; return strategies.yaml, remap.config and the header_rewrite files by relative path.

    :param tmp_path: Scratch directory for the converter's inputs and outputs.
    :param parent_config: parent.config to convert.
    :param remap_config: remap.config to bind.
    """

    (tmp_path / "parent.config").write_text(parent_config)
    (tmp_path / "remap.config").write_text(remap_config)
    result = subprocess.run(
        [
            sys.executable,
            CONVERTER,
            "parent.config",
            "-o",
            "strategies.yaml",
            "--remap",
            "remap.config",
            "--remap-out",
            "remap.out",
            "--hrw-dir",
            "parent_hrw",
            "--report",
            "report.txt",
        ],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stderr
    report = (tmp_path / "report.txt").read_text()
    assert "NOT BOUND" not in report, report
    hrw_files = {str(path.relative_to(tmp_path)): path.read_text() for path in (tmp_path / "parent_hrw").glob("*.conf")}
    return (tmp_path / "strategies.yaml").read_text(), (tmp_path / "remap.out").read_text(), hrw_files


def configure_front(ats_factory: ATSFactory, name: str, dns: DNSServer) -> ATS:
    """Create a front proxy that resolves the parents and origin through the test DNS.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique ATS instance name.
    :param dns: DNS server resolving every test hostname to loopback.
    """

    ats = ats_factory.create(name, enable_cache=False)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is not installed")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "parent_select|next_hop|header_rewrite|url_rewrite",
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            # The cache is off, so every request is uncacheable and would otherwise skip the parents.
            "proxy.config.http.uncacheable_requests_bypass_parent": 0,
            # Every parent listens on loopback, which self detection would mark down.
            "proxy.config.http.parent_proxy.self_detect": 0,
        }
    )
    return ats


def fetch(curl: Curl, ats: ATS, url: str, method: str = "GET") -> str:
    """Return the name of the server that answered url through ats.

    :param curl: Transport-aware curl command runner.
    :param ats: Front proxy to send the request through.
    :param url: Absolute request URL.
    :param method: Request method.
    """

    data = "--data x " if method == "POST" else ""
    result = curl.run_for(ats, f"--silent --show-error {data}--proxy 127.0.0.1:{ats.http_port} '{url}'")
    assert result.returncode == 0, result.output
    return result.stdout


def test_parent2strategies_equivalence(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tmp_path: Path) -> None:
    """The converted configuration sends every request to the same server as parent.config.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param tmp_path: Scratch directory for the converter.
    """

    ports: dict[str, int] = {}
    for name in (*PARENT_NAMES, "origin"):
        _, ports[name] = start_named_server(services, name)
    dns = services.dns("dns")
    dns.add_records({name: ["127.0.0.1"] for name in (*PARENT_NAMES, *FRONT_HOSTS)})
    dns.start()

    parent_config = PARENT_CONFIG.format(**ports)
    remap_config = "\n".join(remap_lines(ports["origin"])) + "\n"
    strategies, converted_remap, hrw_files = convert(tmp_path, parent_config, remap_config)
    assert "@plugin=header_rewrite.so" in converted_remap, converted_remap

    original = configure_front(ats_factory, "ts_parent_config", dns)
    original.parent_config.add_lines(parent_config.splitlines())
    original.remap_config.add_lines(remap_config.splitlines())

    converted = configure_front(ats_factory, "ts_strategies", dns)
    converted.write_config_file("strategies.yaml", strategies)
    converted.remap_config.add_lines(converted_remap.splitlines())
    for path, content in hrw_files.items():
        converted.write_config_file(path, content)

    original.start()
    converted.start()

    requests = [("GET", "http://first.test/a"), ("POST", "http://first.test/a"), ("GET", "http://direct.test/a")]
    requests += [("GET", f"http://{host}/special/x") for host in FRONT_HOSTS]
    requests += [("GET", f"http://hash.test{path}") for path in HASH_PATHS]

    expected = {
        ("GET", "http://first.test/a"): "p1",
        ("POST", "http://first.test/a"): "p2",
        ("GET", "http://direct.test/a"): "origin",
        **{("GET", f"http://{host}/special/x"): "p3" for host in FRONT_HOSTS},
    }
    hash_parents: set[str] = set()
    for method, url in requests:
        via_parent_config = fetch(curl, original, url, method)
        via_strategies = fetch(curl, converted, url, method)
        assert via_strategies == via_parent_config, f"{method} {url}"
        if (method, url) in expected:
            assert via_parent_config == expected[(method, url)], f"{method} {url}"
        else:
            hash_parents.add(via_parent_config)
    # The comparison only exercises the hash ring if requests spread over it.
    assert hash_parents == {"p0", "p1", "p2"}, hash_parents
