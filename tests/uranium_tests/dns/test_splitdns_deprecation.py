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

_SPLITDNS_DEPRECATION = (
    "Split DNS (proxy.config.dns.splitDNS.enabled, proxy.config.dns.splitdns.filename, and splitdns.config) is deprecated in ATS "
    "11.0.0"
)
_NO_NAMEDS_ERROR = "No NAMEDs provided! Disabling SplitDNS"
_MISSING_NAMED_ERROR = "No server specified in splitdns.config"


@pytest.mark.parametrize(
    ("records", "splitdns_lines", "allowed_error", "expect_deprecation"),
    [
        pytest.param(
            {},
            ["dest_domain=example.com named=127.0.0.1:5353"],
            None,
            False,
            id="stock_disabled",
        ),
        pytest.param(
            {"proxy.config.dns.splitDNS.enabled": 1},
            ["# comments only", ""],
            _NO_NAMEDS_ERROR,
            True,
            id="enabled_comments_only",
        ),
        pytest.param(
            {"proxy.config.dns.splitDNS.enabled": 1},
            ["dest_domain=example.com"],
            _MISSING_NAMED_ERROR,
            True,
            id="enabled_invalid_no_named",
        ),
        pytest.param(
            {"proxy.config.dns.splitDNS.enabled": 1},
            ["dest_domain=example.com named=127.0.0.1:5353"],
            None,
            True,
            id="enabled_with_rule",
        ),
    ],
)
def test_splitdns_deprecation_warning(
    ats: ATS,
    records: dict[str, object],
    splitdns_lines: list[str],
    allowed_error: str | None,
    expect_deprecation: bool,
) -> None:
    """Split DNS warns once on startup whenever proxy.config.dns.splitDNS.enabled is enabled.

    :param ats: Unstarted ATS instance with fixture-owned teardown.
    :param records: Record overrides applied to ``records.yaml``.
    :param splitdns_lines: Lines staged into ``splitdns.config``.
    :param allowed_error: Optional expected ``ERROR:`` substring in ``diags.log``.
    :param expect_deprecation: Whether the deprecation warning must be emitted.
    """
    ats.records.update(records)
    ats.splitdns_config.add_lines(splitdns_lines)
    if allowed_error is not None:
        ats.allow_errors(allowed_error)

    ats.start()
    diagnostics = ats.diags_log.read_text(errors="replace")
    if allowed_error is not None:
        assert allowed_error in diagnostics
    assert (_SPLITDNS_DEPRECATION in diagnostics) is expect_deprecation
