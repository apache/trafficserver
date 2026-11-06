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

from tools.uranium.services import ATSFactory

# Each of these would otherwise be read as a literal header name that no real
# header can carry, so the rule would load and silently never remove anything.
BAD_PATTERNS = {
    "unbalanced": "/(x-amz-/",
    "empty": "//",
    "unterminated": "/^x-amz-",
}

BAD_PATTERN_ERROR_MARKER = "failed to initialize operator rm-header"


@pytest.mark.parametrize("pattern", BAD_PATTERNS.values(), ids=BAD_PATTERNS.keys())
def test_header_rewrite_rm_header_bad_regex(ats_factory: ATSFactory, pattern: str) -> None:
    """A malformed rm-header pattern fails the configuration load.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param pattern: The malformed rm-header argument.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    ats.write_config_file("bad_regex.conf", f"cond %{{SEND_RESPONSE_HDR_HOOK}}\n  rm-header {pattern}\n")
    ats.remap_config.add_line("map http://bad.example.com/ http://127.0.0.1/ "
                              "@plugin=header_rewrite.so @pparam=bad_regex.conf")
    ats.expect_start_failure(BAD_PATTERN_ERROR_MARKER)
    ats.start()
    assert BAD_PATTERN_ERROR_MARKER in ats.diags_log.read_text(errors="replace")
