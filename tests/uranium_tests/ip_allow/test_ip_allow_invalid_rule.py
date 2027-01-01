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

import pytest

from tools.uranium.services import ATSFactory, Curl, wait_for_file_lines


@pytest.mark.parametrize("line", ["method: GET", "methods: []"])
def test_ip_allow_invalid_rule(ats_factory: ATSFactory, curl: Curl, line: str) -> None:
    """Refuse a rule that would apply to other methods than intended.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Transport-aware curl command runner.
    :param line: Last line of the rule.
    """

    if curl.uses_uds:
        pytest.skip("address rules do not apply to Unix domain sockets")
    ats = ats_factory.create("ts")
    ats.ip_allow_config.add_lines(f"ip_allow:\n  - apply: in\n    ip_addrs: 0/0\n    action: allow\n    {line}\n")
    ats.allow_errors("ip_allow.yaml")

    ats.start()
    wait_for_file_lines(ats.diags_log, "ERROR: ip_allow.yaml failed to load", 1)
    # Without rules, every client is denied.
    result = curl.run_for(ats, f"--silent http://127.0.0.1:{ats.http_port}/")
    assert result.returncode == 52, result.output
