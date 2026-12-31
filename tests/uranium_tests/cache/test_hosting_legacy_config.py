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
"""Traffic Server's choice between hosting.config and hosting.yaml.

A lone hosting.config is still read, with a deprecation warning, and a reload
refuses to switch files when the other one appears later; see
test_hosting_yaml.py. When it sits next to a hosting.yaml, as after an upgrade
that installs the stock, empty YAML file, Traffic Server refuses to start rather
than guess which one assigns the volumes.
"""

import re
from pathlib import Path

from tools.uranium.services import ATSFactory

LEGACY_LINE = "hostname=* volume=1\n"


def test_hosting_legacy_and_yaml_conflict(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """hosting.config next to hosting.yaml stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    legacy = tmp_path / "hosting.config"
    legacy.write_text(LEGACY_LINE)

    ats = ats_factory.create("ts", disable_log_checks=True)
    ats.copy_to_config(legacy)
    command = (
        f"traffic_ctl config convert hosting '{ats.config_directory / 'hosting.config'}' '{ats.config_directory / 'hosting.yaml'}'"
    )
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start: found 1 configuration file.*hosting\.yaml both exist.*" + re.escape(command),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" not in diags
