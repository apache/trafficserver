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

import os
import re
import time
from pathlib import Path

from tools.uranium.services import ATS, ATSFactory

LEGACY_LINE = "dest_domain=example.com action=never-cache\n"
YAML_DOCUMENT = "cache:\n  - match:\n      dest_domain: example.com\n    action:\n      cache: never\n"
DEPRECATION = "is in a deprecated format"
CONFLICT = "Not loading cache rules"
LOADED = "Cache configuration finished loading"
RELOAD_TIMEOUT = 30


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


def change_config_file(ats: ATS, name: str, content: str) -> None:
    """Write a file in the configuration directory with an mtime newer than any before.

    :param ats: Traffic Server instance whose configuration directory holds the file.
    :param name: Name of the file in the configuration directory.
    :param content: Complete file contents.
    """

    path = ats.config_directory / name
    path.write_text(content)
    # Reload detection compares whole-second mtimes, so move the mtime clearly forward.
    future = time.time() + 5
    os.utime(path, (future, future))
    ats.chown_for_ats(ats.config_directory)


def reload_and_expect_conflict(ats: ATS, token: str, legacy_name: str, yaml_name: str) -> None:
    """Reload ATS and require the cache rules reload to fail as ambiguous.

    :param ats: Running Traffic Server instance whose configuration directory holds both files.
    :param token: Reload token used to query the reload's status.
    :param legacy_name: Name of the legacy file in the configuration directory.
    :param yaml_name: Name of the YAML file beside it.
    """

    loads_before = ats.diags_log.read_text(errors="replace").count(LOADED)
    ats.traffic_ctl("config", "reload", "-t", token)
    # The reload framework reports why a config failed through the reload's status.
    deadline = time.monotonic() + RELOAD_TIMEOUT
    status = ats.traffic_ctl("config", "status", "-t", token)
    while CONFLICT not in status.output and time.monotonic() < deadline:
        time.sleep(0.2)
        status = ats.traffic_ctl("config", "status", "-t", token)
    assert CONFLICT in status.output, status.output
    assert convert_command(ats, legacy_name, yaml_name) in status.output, status.output

    # The active rules stay in place: the failed load never swaps in a new table.
    diags = ats.diags_log.read_text(errors="replace")
    assert f"{CONFLICT}:" in diags
    assert diags.count(LOADED) == loads_before, diags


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


def test_cache_yaml_appears_after_startup(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """A cache.yaml created beside a lone cache.config fails the reload and keeps the rules.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    ats = ats_factory.create("ts", disable_log_checks=True)
    # Point ATS at a YAML file that does not exist, leaving cache.config as the only cache rule file.
    ats.records.update({"proxy.config.cache.control.filename": "absent_cache.yaml"})
    ats.copy_to_config(write_legacy_file(tmp_path, "cache.config"))
    ats.start()
    assert f"cache.config {DEPRECATION}" in ats.diags_log.read_text(errors="replace")

    change_config_file(ats, "absent_cache.yaml", YAML_DOCUMENT)
    reload_and_expect_conflict(ats, "cache_yaml_appears", "cache.config", "absent_cache.yaml")


def test_cache_legacy_file_appears_after_startup(ats_factory: ATSFactory) -> None:
    """A cache.config created beside cache.yaml fails the reload and keeps the rules.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", disable_log_checks=True)
    ats.start()

    # cache.config is watched, so its appearance alone triggers the cache rules reload.
    change_config_file(ats, "cache.config", LEGACY_LINE)
    reload_and_expect_conflict(ats, "cache_legacy_appears", "cache.config", "cache.yaml")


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
