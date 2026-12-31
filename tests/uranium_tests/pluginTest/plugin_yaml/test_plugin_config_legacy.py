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
"""Startup handling of the deprecated plugin.config.

A plugin.config is still read, with a deprecation warning, when it is the
only global plugin file. When it sits next to a plugin.yaml, as after an
upgrade that installs the stock plugin.yaml, Traffic Server refuses to start
rather than guess which file lists the operator's plugins.
"""

import re
from pathlib import Path

from tools.uranium.services import ATS, ATSFactory, Curl

DEPRECATION = "plugin.config is in a deprecated format"
XDEBUG_LINE = "xdebug.so --enable=x-cache"


def convert_command(ats: ATS) -> str:
    """The convert command ATS recommends for the instance's plugin.config.

    :param ats: Traffic Server instance whose configuration directory holds the files.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    legacy = ats.config_directory / "plugin.config"
    yaml = ats.config_directory / "plugin.yaml"
    return f"traffic_ctl config convert plugin_config '{legacy}' '{yaml}'"


def assert_xdebug_loaded(ats: ATS, curl: Curl, path: str) -> None:
    """Require the global xdebug plugin to add its X-Cache header to a response.

    :param ats: Running ATS process to query.
    :param curl: Curl command helper.
    :param path: Unique request path, so the response is a cache miss.
    """

    url = f"http://127.0.0.1:{ats.http_port}/cache/10/{path}"
    result = curl.run_for(ats, f"--verbose --output /dev/null --header 'X-Debug: x-cache' '{url}'")
    assert result.returncode == 0, result.output
    assert "< X-Cache: miss" in result.output, result.output


def test_plugin_config_and_yaml_conflict(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """plugin.config next to plugin.yaml stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    legacy = tmp_path / "plugin.config"
    legacy.write_text(f"{XDEBUG_LINE}\n")

    ats = ats_factory.create("ts", disable_log_checks=True)
    ats.copy_to_config(legacy)
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start: found 1 configuration file.*plugin\.yaml both exist.*" + re.escape(convert_command(ats)),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" not in diags


def test_plugin_config_read_alone(ats_factory: ATSFactory, curl: Curl) -> None:
    """A lone plugin.config loads its plugins and logs a deprecation warning with the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    """

    ats = ats_factory.create("ts")
    ats.use_legacy_plugin_config()
    ats.plugin_config.add_line(XDEBUG_LINE)
    ats.remap_config.add_line("map / http://127.0.0.1/ @plugin=generator.so")
    ats.start()

    assert_xdebug_loaded(ats, curl, "plugin-config-alone")
    diags = ats.diags_log.read_text(errors="replace")
    assert DEPRECATION in diags
    assert convert_command(ats) in diags


def test_plugin_yaml_read_alone(ats_factory: ATSFactory, curl: Curl) -> None:
    """A lone plugin.yaml loads its plugins without a deprecation warning.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    """

    ats = ats_factory.create("ts")
    ats.plugin_config.add_line(XDEBUG_LINE)
    ats.remap_config.add_line("map / http://127.0.0.1/ @plugin=generator.so")
    ats.start()

    assert_xdebug_loaded(ats, curl, "plugin-yaml-alone")
    assert "deprecated format" not in ats.diags_log.read_text(errors="replace")


def test_verify_config_reports_plugin_config_and_yaml(ats_factory: ATSFactory) -> None:
    """verify_config reports plugin.config next to plugin.yaml as a plugin load error, not an Emergency.

    The startup check of legacy files is skipped in command mode, since
    verify_config may check a directory other than the installed one, so the
    plugin loader itself has to notice the conflict.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    conflict = r"plugin\.config and \S*plugin\.yaml both exist"
    ats.allow_errors(conflict)
    ats.start()
    # Written after start, which this conflict would stop.
    (ats.config_directory / "plugin.config").write_text(f"{XDEBUG_LINE}\n")
    result = ats.run("traffic_server", "-C", "verify_config")
    # Under ASAN, LeakSanitizer replaces the exit status, so check the status the command prints.
    assert "ERROR: Failed to load plugins, exitStatus 4" in result.stderr, result.output
    diags = ats.diags_log.read_text(errors="replace")
    assert re.search(r"ERROR: \S*" + conflict + r".*" + re.escape(convert_command(ats)), diags), diags
    assert "EMERGENCY" not in result.output + diags, result.output + diags
