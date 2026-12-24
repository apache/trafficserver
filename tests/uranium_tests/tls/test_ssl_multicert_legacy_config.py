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
"""Traffic Server's choice between ssl_multicert.config and ssl_multicert.yaml.

A legacy ssl_multicert.config is still read, with a deprecation warning, when it
is the only multicert file. When it sits next to an ssl_multicert.yaml, as after
an upgrade that installs the stock YAML file, Traffic Server refuses to start
rather than guess which one holds the certificates, and a reload refuses to switch
files when the other one appears later.
"""

import os
import re
import time
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl

LEGACY_LINE = "dest_ip=* ssl_cert_name=server.pem ssl_key_name=server.key\n"
DEPRECATION = "is in a deprecated format"
YAML_DOCUMENT = "ssl_multicert:\n  - dest_ip: '*'\n    ssl_cert_name: server.pem\n    ssl_key_name: server.key\n"
RELOAD_TIMEOUT = 30


def convert_command(ats: ATS, legacy_name: str, yaml_name: str) -> str:
    """The convert command ATS recommends for a legacy multicert file.

    :param ats: Traffic Server instance whose configuration directory holds both files.
    :param legacy_name: Name of the legacy file in the configuration directory.
    :param yaml_name: Name of the YAML file to convert it into.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    legacy = ats.config_directory / legacy_name
    yaml = ats.config_directory / yaml_name
    return f"traffic_ctl config convert ssl_multicert '{legacy}' '{yaml}'"


def start_with_lone_legacy_file(ats_factory: ATSFactory, tmp_path: Path, **options: object) -> ATS:
    """Start ATS with ssl_multicert.config as its only multicert file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    :param options: Further options for the ATS instance.
    :return: The running ATS instance.
    """

    ats = ats_factory.create("ts", enable_tls=True, **options)
    # Point ATS at a YAML file that does not exist, leaving the legacy file as the only multicert file.
    ats.records.update({"proxy.config.ssl.server.multicert.filename": "absent_multicert.yaml"})
    ats.copy_to_config(write_legacy_file(tmp_path, "ssl_multicert.config"))
    ats.start()
    return ats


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


def wait_for_diags_count(ats: ATS, text: str, count: int) -> None:
    """Wait until diags.log holds @a text at least @a count times.

    :param ats: Traffic Server instance whose diags.log to read.
    :param text: Text to count.
    :param count: Number of occurrences to wait for.
    """

    deadline = time.monotonic() + RELOAD_TIMEOUT
    while time.monotonic() < deadline:
        if ats.diags_log.read_text(errors="replace").count(text) >= count:
            return
        time.sleep(0.2)
    raise AssertionError(f"diags.log did not hold {text!r} {count} times within {RELOAD_TIMEOUT}s")


def write_legacy_file(directory: Path, name: str) -> Path:
    """Write a legacy multicert file that serves Uranium's default certificate.

    :param directory: Directory to write the file in.
    :param name: File name, which ATS sees in its configuration directory.
    :return: Path of the written file.
    """

    legacy = directory / name
    legacy.write_text(LEGACY_LINE)
    return legacy


def assert_tls_served(ats: ATS, curl: Curl) -> None:
    """Require a TLS handshake with ATS to succeed, so a certificate was loaded.

    :param ats: Running ATS process to query.
    :param curl: Curl command helper.
    """

    result = curl.run_for(ats, f"--silent --insecure --output /dev/null https://127.0.0.1:{ats.https_port}/")
    assert result.returncode == 0, result.output


def test_ssl_multicert_legacy_and_yaml_conflict(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """ssl_multicert.config next to ssl_multicert.yaml stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    ats = ats_factory.create("ts", enable_tls=True, disable_log_checks=True)
    ats.copy_to_config(write_legacy_file(tmp_path, "ssl_multicert.config"))
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start: found 1 configuration file.*ssl_multicert\.yaml both exist.*"
        + re.escape(convert_command(ats, "ssl_multicert.config", "ssl_multicert.yaml")),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" not in diags


def test_ssl_multicert_legacy_file_read_alone(ats_factory: ATSFactory, curl: Curl, tmp_path: Path) -> None:
    """ssl_multicert.config is read when the YAML file it was replaced by is absent.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    if curl.uses_uds:
        pytest.skip("the handshake check requires a TCP listener")
    ats = start_with_lone_legacy_file(ats_factory, tmp_path)

    assert_tls_served(ats, curl)
    diags = ats.diags_log.read_text(errors="replace")
    assert f"ssl_multicert.config {DEPRECATION}" in diags
    assert convert_command(ats, "ssl_multicert.config", "absent_multicert.yaml") in diags


def test_ssl_multicert_legacy_file_reloads(ats_factory: ATSFactory, curl: Curl, tmp_path: Path) -> None:
    """An edit to a lone ssl_multicert.config reloads the certificates.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    if curl.uses_uds:
        pytest.skip("the handshake check requires a TCP listener")
    ats = start_with_lone_legacy_file(ats_factory, tmp_path)
    loaded = f"{ats.config_directory / 'ssl_multicert.config'} finished loading"
    wait_for_diags_count(ats, loaded, 1)
    loads_at_startup = ats.diags_log.read_text(errors="replace").count(loaded)

    change_config_file(ats, "ssl_multicert.config", f"# Edited after startup.\n{LEGACY_LINE}")
    result = ats.traffic_ctl("config", "reload")
    assert result.returncode == 0, result.output

    wait_for_diags_count(ats, loaded, loads_at_startup + 1)
    assert_tls_served(ats, curl)


def test_ssl_multicert_yaml_appears_after_startup(ats_factory: ATSFactory, curl: Curl, tmp_path: Path) -> None:
    """A YAML file created beside a lone ssl_multicert.config fails the reload and keeps the certificates.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    if curl.uses_uds:
        pytest.skip("the handshake check requires a TCP listener")
    ats = start_with_lone_legacy_file(ats_factory, tmp_path, disable_log_checks=True)

    change_config_file(ats, "absent_multicert.yaml", YAML_DOCUMENT)
    token = "multicert_conflict"
    ats.traffic_ctl("config", "reload", "-t", token)

    # The reload framework reports why a config failed through the reload's status.
    expected = convert_command(ats, "ssl_multicert.config", "absent_multicert.yaml")
    deadline = time.monotonic() + RELOAD_TIMEOUT
    status = ats.traffic_ctl("config", "status", "-t", token)
    while "Not loading SSL certificates" not in status.output and time.monotonic() < deadline:
        time.sleep(0.2)
        status = ats.traffic_ctl("config", "status", "-t", token)
    assert "Not loading SSL certificates" in status.output, status.output
    assert expected in status.output, status.output

    diags = ats.diags_log.read_text(errors="replace")
    assert f"{ats.config_directory / 'absent_multicert.yaml'} failed to load" in diags
    assert f"{ats.config_directory / 'absent_multicert.yaml'} finished loading" not in diags
    assert_tls_served(ats, curl)


def test_ssl_multicert_legacy_file_appears_after_startup(ats_factory: ATSFactory, curl: Curl) -> None:
    """An ssl_multicert.config created beside ssl_multicert.yaml fails the reload and keeps the certificates.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    """

    if curl.uses_uds:
        pytest.skip("the handshake check requires a TCP listener")
    ats = ats_factory.create("ts", enable_tls=True, disable_log_checks=True)
    ats.start()

    # The legacy file is watched, so its appearance alone triggers the certificate reload.
    change_config_file(ats, "ssl_multicert.config", LEGACY_LINE)
    token = "multicert_legacy_appears"
    ats.traffic_ctl("config", "reload", "-t", token)

    expected = convert_command(ats, "ssl_multicert.config", "ssl_multicert.yaml")
    deadline = time.monotonic() + RELOAD_TIMEOUT
    status = ats.traffic_ctl("config", "status", "-t", token)
    while "Not loading SSL certificates" not in status.output and time.monotonic() < deadline:
        time.sleep(0.2)
        status = ats.traffic_ctl("config", "status", "-t", token)
    assert "Not loading SSL certificates" in status.output, status.output
    assert expected in status.output, status.output
    assert_tls_served(ats, curl)


def test_ssl_multicert_record_names_legacy_file(ats_factory: ATSFactory, curl: Curl, tmp_path: Path) -> None:
    """A multicert filename record that names a .config file is read as a legacy file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    if curl.uses_uds:
        pytest.skip("the handshake check requires a TCP listener")
    ats = ats_factory.create("ts", enable_tls=True)
    ats.records.update({"proxy.config.ssl.server.multicert.filename": "custom_multicert.config"})
    ats.copy_to_config(write_legacy_file(tmp_path, "custom_multicert.config"))
    ats.start()

    assert_tls_served(ats, curl)
    diags = ats.diags_log.read_text(errors="replace")
    assert f"custom_multicert.config {DEPRECATION}" in diags
    custom_yaml = ats.config_directory / "custom_multicert.yaml"
    assert convert_command(ats, "custom_multicert.config", "custom_multicert.yaml") in diags
    assert f"then set proxy.config.ssl.server.multicert.filename to {custom_yaml}" in diags
