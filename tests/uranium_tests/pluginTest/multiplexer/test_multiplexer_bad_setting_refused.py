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

from tools.uranium.services import ATS, ATSFactory


def configure_ats(ats_factory: ATSFactory, setting: str) -> ATS:
    """Configure a multiplexer rule carrying one malformed or unknown setting.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param setting: The malformed or unknown ``pparam`` under test.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("multiplexer.so"):
        pytest.skip("multiplexer.so is not installed")
    ats.remap_config.add_line(
        f"map http://origin.server.com http://127.0.0.1:8080 @plugin=multiplexer.so @pparam=copy.server.com @pparam={setting}"
    )
    # The core's remap error line carries the plugin's reason, which is what an operator reloading the
    # configuration sees.
    ats.expect_start_failure(
        r"failed to add remap rule at .* line 1: failed to create instance for plugin multiplexer\.so: "
        rf"\[multiplexer\] invalid \w+ '{re.escape(setting)}'",
        33,
    )
    return ats


@pytest.mark.parametrize(
    "setting",
    (
        "proxy.config.multiplexer.sample=150%",
        "proxy.config.multiplexer.sample=ten",
        "proxy.config.multiplexer.sample=",
        "proxy.config.multiplexer.sampel=10%",
        "sample=10%",
    ),
)
def test_multiplexer_bad_setting_refused(ats_factory: ATSFactory, setting: str) -> None:
    """A malformed or unknown multiplexer setting fails remap loading instead of being taken as an origin.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param setting: The malformed or unknown ``pparam`` under test.
    """
    _ats = configure_ats(ats_factory, setting)

    _ats.start()
    assert not _ats.is_running
