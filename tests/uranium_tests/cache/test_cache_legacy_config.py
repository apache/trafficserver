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
"""Verify how traffic_server chooses between cache.config and cache.yaml.

A legacy cache.config is still read, with a deprecation warning, when it is the
only cache rule file; cache-config-additive.test.yaml checks that its rules
apply. When it sits next to a cache.yaml, as after an upgrade that installs the
stock, rule-free cache.yaml, Traffic Server refuses to start rather than guess
which file holds the operator's cache rules.
"""

from pathlib import Path
import re

from tools.uranium.services import ATS, ATSFactory

LEGACY_LINE = "dest_domain=example.com action=never-cache\n"
DEPRECATION = "is in a deprecated format"


def convert_command(ats: ATS, legacy_name: str, yaml_name: str) -> str:
    """The convert command ATS recommends for a legacy cache rule file.

    :param ats: Traffic Server instance whose configuration directory holds the files.
    :param legacy_name: Name of the legacy file in the configuration directory.
    :param yaml_name: Name of the YAML file to convert it into.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    legacy = ats.config_directory / legacy_name
    yaml = ats.config_directory / yaml_name
    return f"traffic_ctl config convert cache '{legacy}' '{yaml}'"


def write_legacy_file(directory: Path, name: str) -> Path:
    """Write a legacy cache rule file.

    :param directory: Directory to write the file in.
    :param name: File name, which ATS sees in its configuration directory.
    :return: Path of the written file.
    """

    legacy = directory / name
    legacy.write_text(LEGACY_LINE)
    return legacy


def test_cache_legacy_and_yaml_conflict(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """cache.config next to cache.yaml stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    ats = ats_factory.create("ts", disable_log_checks=True)
    ats.copy_to_config(write_legacy_file(tmp_path, "cache.config"))
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start: found 1 configuration file.*cache\.yaml both exist.*"
        + re.escape(convert_command(ats, "cache.config", "cache.yaml")),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" not in diags


def test_cache_record_names_legacy_file(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """A cache control filename record that names a .config file is read as a legacy file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    ats = ats_factory.create("ts")
    ats.records.update({"proxy.config.cache.control.filename": "custom_cache.config"})
    ats.copy_to_config(write_legacy_file(tmp_path, "custom_cache.config"))
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert f"custom_cache.config {DEPRECATION}" in diags
    # The record names the legacy file, so the advice also says to point the record at the converted file.
    yaml = ats.config_directory / "custom_cache.yaml"
    assert (
        f"{convert_command(ats, 'custom_cache.config', 'custom_cache.yaml')}, then set proxy.config.cache.control.filename to {yaml}."
        in diags
    )


def test_cache_yaml_read_alone(ats_factory: ATSFactory) -> None:
    """cache.yaml without a cache.config beside it starts without a deprecation warning.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" in diags
    assert DEPRECATION not in diags
