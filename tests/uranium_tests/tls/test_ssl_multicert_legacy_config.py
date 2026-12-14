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
"""Traffic Server refuses to start on a legacy ssl_multicert.config.

An upgrade installs the stock, empty ssl_multicert.yaml next to the operator's
old file, so starting anyway would serve TLS with no certificates.
"""

import re
from pathlib import Path

from tools.uranium.services import ATSFactory

CONVERT_COMMAND = "traffic_ctl config convert ssl_multicert ssl_multicert.config ssl_multicert.yaml"
LEGACY_LINE = "dest_ip=* ssl_cert_name=server.pem ssl_key_name=server.key\n"


def test_ssl_multicert_legacy_file_in_config_dir(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """A leftover ssl_multicert.config stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """
    legacy = tmp_path / "ssl_multicert.config"
    legacy.write_text(LEGACY_LINE)

    ats = ats_factory.create("ts", enable_tls=True, disable_log_checks=True)
    ats.copy_to_config(legacy)
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start .* found 1 legacy configuration file.*" + re.escape(CONVERT_COMMAND), return_code=33
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "ssl_multicert.config is no longer read" in diags
    assert CONVERT_COMMAND in diags
    assert "Traffic Server is fully initialized" not in diags


def test_ssl_multicert_record_names_legacy_file(ats_factory: ATSFactory) -> None:
    """A multicert filename record that names a .config file stops startup.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    ats = ats_factory.create("ts", enable_tls=True, disable_log_checks=True)
    ats.records.update({"proxy.config.ssl.server.multicert.filename": "custom_multicert.config"})
    ats.expect_start_failure(
        r"EMERGENCY: Refusing to start .* found 1 legacy configuration file.*custom_multicert\.config", return_code=33
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "proxy.config.ssl.server.multicert.filename names" in diags
    assert "custom_multicert.config" in diags
    assert "Traffic Server is fully initialized" not in diags
