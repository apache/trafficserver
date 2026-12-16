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

import re

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

DEPRECATED_WARNING = r"remap\.config is in a deprecated format\. ATS reads it in place of remap\.yaml for now"


def convert_command(ats: ATS) -> str:
    """The convert command ATS recommends for the instance's remap.config.

    :param ats: Traffic Server instance whose configuration directory holds the files.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    legacy = ats.config_directory / "remap.config"
    yaml = ats.config_directory / "remap.yaml"
    return f"traffic_ctl config convert remap '{legacy}' '{yaml}'"


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create an origin that names the remap file whose rule routed each request.

    :param services: Factory owning the origin and its cleanup.
    """
    origin = services.origin("origin")
    for source in ("legacy", "yaml"):
        origin.add_response(
            {"headers": f"GET /{source}/ HTTP/1.1\r\nHost: origin.example.com\r\n\r\n", "body": ""},
            {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": f"hit:{source}"},
        )
    return origin


def add_legacy_rule(ats: ATS, origin: OriginServer) -> None:
    """Map legacy.example.com in remap.config.

    :param ats: Traffic Server instance whose remap.config receives the rule.
    :param origin: Origin the rule routes to.
    """
    ats.remap_config.add_line(f"map http://legacy.example.com/ http://127.0.0.1:{origin.port}/legacy/")


def add_yaml_rule(ats: ATS, origin: OriginServer) -> None:
    """Map yaml.example.com in remap.yaml.

    :param ats: Traffic Server instance whose remap.yaml receives the rule.
    :param origin: Origin the rule routes to.
    """
    ats.remap_yaml.add_lines(
        [
            "remap:",
            "  - type: map",
            "    from: {url: 'http://yaml.example.com/'}",
            f"    to: {{url: 'http://127.0.0.1:{origin.port}/yaml/'}}",
        ]
    )


def assert_routed(curl: Curl, ats: ATS, host: str, expected: str | None) -> None:
    """Request @a host and check which remap file's rule served it.

    :param curl: Transport-aware request client.
    :param ats: Traffic Server instance that receives the request.
    :param host: Host header sent with the request.
    :param expected: Origin path the request reaches, or None when no rule maps the host.
    """
    result = curl.get(ats, "/", headers={"Host": host}, options="--verbose")
    assert result.returncode == 0, result.output
    if expected is None:
        assert "hit:" not in result.stdout, result.output
    else:
        assert f"hit:{expected}" in result.stdout, result.output


def diags_matching(ats: ATS, pattern: str) -> list[str]:
    """Return the diags.log WARNING lines matching @a pattern.

    :param ats: Traffic Server instance whose diags.log is read.
    :param pattern: Regular expression searched for in each line.
    """
    lines = ats.diags_log.read_text(errors="replace").splitlines()
    return [line for line in lines if "WARNING:" in line and re.search(pattern, line)]


def test_remap_config_only_warns_deprecated(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A lone remap.config still loads, and the warning names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the origin.
    :param curl: Transport-aware request client.
    """
    origin = configure_origin(services)
    ats = ats_factory.create("ats")
    add_legacy_rule(ats, origin)
    origin.start()
    ats.start()

    assert_routed(curl, ats, "legacy.example.com", "legacy")
    assert diags_matching(ats, DEPRECATED_WARNING + ".*" + re.escape(convert_command(ats))), ats.diags_log.read_text(
        errors="replace"
    )


def test_remap_config_and_remap_yaml_stop_startup(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """remap.config next to remap.yaml stops startup, since either could hold the rules to use.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the origin.
    """
    origin = configure_origin(services)
    ats = ats_factory.create("ats", disable_log_checks=True)
    add_legacy_rule(ats, origin)
    add_yaml_rule(ats, origin)
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start: found 1 configuration file.*remap\.config and \S*remap\.yaml both exist.*"
        + re.escape(convert_command(ats)),
        return_code=33,
    )
    ats.start()

    assert "Traffic Server is fully initialized" not in ats.diags_log.read_text(errors="replace")


def test_remap_yaml_only_is_quiet(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A lone remap.yaml loads without the remap.config deprecation warning.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the origin.
    :param curl: Transport-aware request client.
    """
    origin = configure_origin(services)
    ats = ats_factory.create("ats")
    add_yaml_rule(ats, origin)
    origin.start()
    ats.start()

    assert_routed(curl, ats, "yaml.example.com", "yaml")
    assert not (ats.config_directory / "remap.config").exists()
    assert not diags_matching(ats, DEPRECATED_WARNING)


@pytest.mark.parametrize("use_yaml", (False, True), ids=("remap_config", "remap_yaml"))
def test_unparseable_remap_file_stops_startup(ats_factory: ATSFactory, use_yaml: bool) -> None:
    """A remap file that fails to parse at startup stops Traffic Server and names the file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param use_yaml: Break remap.yaml instead of remap.config.
    """
    ats = ats_factory.create("ats", disable_log_checks=True)
    if use_yaml:
        ats.remap_yaml.add_lines(["remap:", "  - type: not_a_mapping_type", "    from: {url: 'http://x.example.com/'}"])
        filename = r"remap\.yaml"
    else:
        ats.remap_config.add_line("not_a_mapping_type http://x.example.com/ http://127.0.0.1:1/")
        filename = r"remap\.config"
    ats.expect_start_failure(rf"{filename} failed to load", (33, 70))
    ats.start()
