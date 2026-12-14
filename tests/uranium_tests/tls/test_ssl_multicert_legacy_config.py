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
rather than guess which one holds the certificates.
"""

import re
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl

CONVERT_COMMAND = "traffic_ctl config convert ssl_multicert ssl_multicert.config ssl_multicert.yaml"
LEGACY_LINE = "dest_ip=* ssl_cert_name=server.pem ssl_key_name=server.key\n"
DEPRECATION = "is in a deprecated format"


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
        r"EMERGENCY: Refusing to start: found 1 configuration file.*ssl_multicert\.yaml both exist.*" + re.escape(CONVERT_COMMAND),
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
    ats = ats_factory.create("ts", enable_tls=True)
    # Point ATS at a YAML file that does not exist, leaving the legacy file as the only multicert file.
    ats.records.update({"proxy.config.ssl.server.multicert.filename": "absent_multicert.yaml"})
    ats.copy_to_config(write_legacy_file(tmp_path, "ssl_multicert.config"))
    ats.start()

    assert_tls_served(ats, curl)
    diags = ats.diags_log.read_text(errors="replace")
    assert f"ssl_multicert.config {DEPRECATION}" in diags
    assert CONVERT_COMMAND in diags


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
