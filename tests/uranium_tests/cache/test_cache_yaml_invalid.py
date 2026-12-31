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
"""Verify that traffic_server will not start on a cache.yaml it cannot use whole.

Starting with only some of the configured rules could cache responses that a
dropped never-cache rule exists to keep out of cache.
"""

from dataclasses import dataclass

import pytest

from tools.uranium.services import ATSFactory

# Return codes a Fatal startup exit may produce.
FATAL_RETURN_CODES = (33, 70)

VALID_RULE = {"match": {"dest_domain": "example.com"}, "action": {"ttl_in_cache": "1d"}}


@dataclass(frozen=True)
class InvalidCacheYaml:
    """A cache.yaml that traffic_server must refuse at startup."""

    description: str  # What the case exercises.
    rule: dict  # The rule that makes the file unusable, listed after a valid rule.
    diagnostic: str  # Regular expression the startup failure must match.


CASES = [
    InvalidCacheYaml(
        "misspelled cache action",
        {"match": {"dest_domain": "private.example.com"}, "action": {"cache": "nevr"}},
        r"Refusing to start without the configured cache rules.*cache\.yaml failed to load.*must be 'never' or 'standard'",
    ),
    InvalidCacheYaml(
        "unknown scheme",
        {"match": {"dest_domain": "private.example.com", "scheme": "htps"}, "action": {"cache": "never"}},
        r"Refusing to start without the configured cache rules.*cache\.yaml failed to load.*invalid scheme 'htps'",
    ),
    InvalidCacheYaml(
        "rule the table rejects",
        {"match": {"url_regex": "("}, "action": {"cache": "never"}},
        r"Refusing to start without the configured cache rules.*cache\.yaml failed to load: 1 of 2 rules were rejected",
    ),
]


@pytest.mark.parametrize("case", CASES, ids=[case.description for case in CASES])
def test_cache_yaml_invalid_at_startup(ats_factory: ATSFactory, case: InvalidCacheYaml) -> None:
    """An unusable cache.yaml stops startup and says why.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param case: The unusable cache.yaml and the diagnostic it must produce.
    """

    ats = ats_factory.create("ts", disable_log_checks=True)
    ats.set_cache_yaml({"cache": [VALID_RULE, case.rule]})
    ats.expect_start_failure(case.diagnostic, return_code=FATAL_RETURN_CODES)
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    assert "Traffic Server is fully initialized" not in diags
