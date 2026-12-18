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

from pathlib import Path

import pytest
from tools.uranium.services import ATS, ATSFactory

TEST_DIRECTORY = Path(__file__).parent

ACCESS_KEY = "AKIAIOSFODNN7EXAMPLE"
SECRET_KEY = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"
HOST = "www.example.com"
KEYS = f"@pparam=--access_key={ACCESS_KEY} @pparam=--secret_key={SECRET_KEY}"

# Each case is a remap rule whose plugin parameters must fail to load, and the
# diagnostic that names the cause. A rules file name stands for "--config <file>".
FAILURE_CASES = (
    pytest.param(
        f"{KEYS} @pparam=--version=awsv4 @pparam=--v4-sign-payload=maybe",
        r"invalid boolean value 'maybe' for v4-sign-payload",
        id="cli-invalid-bool",
    ),
    pytest.param(f"{KEYS} @pparam=--version=awsv4 @pparam=--v4-service=", r"empty v4-service", id="cli-empty-service"),
    pytest.param("v4-invalid-bool.test_input", r"invalid boolean value 'maybe' for v4-double-encode", id="config-invalid-bool"),
    pytest.param("v4-empty-service.test_input", r"empty v4-service", id="config-empty-service"),
)


def plugin_parameters(ats: ATS, spec: str) -> str:
    """Return the remap plugin parameters for a case, staging its rules file if it names one.

    :param ats: Traffic Server instance whose config directory receives the rules file.
    :param spec: Plugin parameters, or the name of a rules file under rules/.
    :return: Plugin parameters to append to the remap line.
    """

    if spec.endswith(".test_input"):
        rules = TEST_DIRECTORY / "rules" / spec
        ats.copy_to_config(rules)
        return f"@pparam=--config @pparam={ats.config_directory / rules.name}"
    return spec


def create_ats(ats_factory: ATSFactory, spec: str) -> ATS:
    """Create a Traffic Server instance with one origin_server_auth remap rule.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param spec: Plugin parameters, or the name of a rules file under rules/.
    :return: The configured Traffic Server instance, not yet started.
    """

    ats = ats_factory.create("ts")
    if not ats.plugin_exists("origin_server_auth.so"):
        pytest.skip("origin_server_auth.so is required")

    ats.records.update({"proxy.config.diags.debug.enabled": 1, "proxy.config.diags.debug.tags": "origin_server_auth"})
    ats.remap_config.add_line(
        f"map http://{HOST}/ http://127.0.0.1:1/ @plugin=origin_server_auth.so {plugin_parameters(ats, spec)}"
    )
    return ats


@pytest.mark.parametrize(("spec", "diagnostic"), FAILURE_CASES)
def test_v4_service_invalid_option(ats_factory: ATSFactory, spec: str, diagnostic: str) -> None:
    """A bad v4-service, v4-sign-payload, or v4-double-encode value stops the remap rule from loading.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param spec: Plugin parameters, or the name of a rules file under rules/, that must fail to load.
    :param diagnostic: Regular expression that the startup failure message must match.
    """

    ats = create_ats(ats_factory, spec)
    ats.expect_start_failure(diagnostic)
    ats.start()
    assert not ats.is_running


def test_v4_service_ignored_with_awsv2(ats_factory: ATSFactory) -> None:
    """The v4 signing options are accepted and ignored with version awsv2.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = create_ats(
        ats_factory,
        f"{KEYS} @pparam=--version=awsv2 @pparam=--v4-service=mediapackagev2 "
        "@pparam=--v4-sign-payload=true @pparam=--v4-double-encode=true",
    )
    ats.start()
    assert ats.is_running
    log = ats.traffic_out.read_text(errors="replace")
    assert "service is not used with AWS auth v2, parameter ignored" in log
