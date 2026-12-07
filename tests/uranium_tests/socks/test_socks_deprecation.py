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
from tools.uranium.services import ATS

_SOCKS_DEPRECATION = (
    "SOCKS proxy support (proxy.config.socks.socks_needed, proxy.config.socks.accept_enabled, and socks.config) is deprecated in "
    "ATS 11.0.0"
)
_MISSING_FILE_ERROR = "Disabled, could not open config file"


@pytest.mark.parametrize(
    ("records", "socks_config", "allowed_error", "expect_deprecation"),
    [
        pytest.param(
            {},
            "no_socks 123.14.15.1 - 123.14.17.4\n",
            None,
            False,
            id="stock_disabled_with_default_no_socks",
        ),
        pytest.param(
            {"proxy.config.socks.socks_needed": 1},
            "# comments only\n\n",
            None,
            True,
            id="enabled_comments_only",
        ),
        pytest.param(
            {
                "proxy.config.socks.socks_needed": 1,
                "proxy.config.socks.default_servers": "127.0.0.1:1080",
            },
            "# comments only\n\n",
            None,
            True,
            id="enabled_default_servers_only",
        ),
        pytest.param(
            {
                "proxy.config.socks.socks_needed": 1,
                "proxy.config.socks.socks_config_file": "missing_socks.config",
            },
            None,
            _MISSING_FILE_ERROR,
            True,
            id="enabled_missing_file",
        ),
        pytest.param(
            {"proxy.config.socks.socks_needed": 1},
            "no_socks 10.0.0.1 - 10.0.0.10\n",
            None,
            True,
            id="enabled_no_socks_only",
        ),
        pytest.param(
            {"proxy.config.socks.socks_needed": 1},
            "auth u testuser testpass\n",
            None,
            True,
            id="enabled_auth_u_only",
        ),
        pytest.param(
            {"proxy.config.socks.socks_needed": 1},
            'dest_ip=10.0.0.0-10.255.255.255 parent="127.0.0.1:1080"\n',
            None,
            True,
            id="enabled_parent_only",
        ),
    ],
)
def test_socks_deprecation_warning(
    ats: ATS,
    records: dict[str, object],
    socks_config: str | None,
    allowed_error: str | None,
    expect_deprecation: bool,
) -> None:
    """SOCKS warns on startup whenever proxy.config.socks.socks_needed is enabled.

    :param ats: Unstarted ATS instance with fixture-owned teardown.
    :param records: Record overrides applied to ``records.yaml``.
    :param socks_config: Contents staged into ``socks.config``, or ``None``.
    :param allowed_error: Optional expected ``ERROR:`` substring in ``diags.log``.
    :param expect_deprecation: Whether the deprecation warning must be emitted.
    """
    ats.records.update(records)
    if socks_config is not None:
        ats.write_config_file("socks.config", socks_config)
    if allowed_error is not None:
        ats.allow_errors(allowed_error)

    ats.start()
    diagnostics = ats.diags_log.read_text(errors="replace")
    if allowed_error is not None:
        assert allowed_error in diagnostics
    assert (_SOCKS_DEPRECATION in diagnostics) is expect_deprecation
