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
"""Traffic Server refuses to start on a legacy storage.config or volume.config.

An upgrade installs the stock storage.yaml, a single 256M span, next to the
operator's old files, so starting anyway would ignore the real cache disks.
"""

import re
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory

CONVERT_COMMAND = "traffic_ctl config convert storage storage.config volume.config storage.yaml"

LEGACY_CONTENT = {
    "storage.config": "/var/cache/disk1 268435456 volume=1\n",
    "volume.config": "volume=1 scheme=http size=100%\n",
}


@pytest.mark.parametrize(
    "legacy_files", (("storage.config",), ("volume.config",), ("storage.config", "volume.config")), ids=lambda f: "+".join(f)
)
def test_legacy_storage_files(ats_factory: ATSFactory, tmp_path: Path, legacy_files: tuple[str, ...]) -> None:
    """Each leftover legacy storage file stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy files staged into the config directory.
    :param legacy_files: Names of the legacy files staged into the config directory.
    """
    ats = ats_factory.create("ts", disable_log_checks=True)
    for name in legacy_files:
        legacy = tmp_path / name
        legacy.write_text(LEGACY_CONTENT[name])
        ats.copy_to_config(legacy)
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        rf"EMERGENCY: Refusing to start .* found {len(legacy_files)} legacy configuration file.*" + re.escape(CONVERT_COMMAND),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    for name in legacy_files:
        assert f"{name} is no longer read; ATS reads only storage.yaml" in diags
    assert CONVERT_COMMAND in diags
    if "volume.config" in legacy_files:
        assert "add these volumes to storage.yaml by hand" in diags
    assert "Traffic Server is fully initialized" not in diags
