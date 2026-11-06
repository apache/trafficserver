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

# Each argument starts with '/', so it is read as a pattern, and each is one an
# operator could plausibly write by mistake. Loading any of them would leave a
# rule that removes nothing, removes every header, or ignores part of what was
# written, so each must be rejected with the reason that applies to it.
BAD_PATTERNS = {
    "unbalanced": ("/(x-amz-/", "does not compile"),
    "empty": ("//", "must be a non-empty /regex/"),
    "unterminated": ("/^x-amz-", "must be a non-empty /regex/"),
    "matches-every-name": ("/x-amz-|/", "matches every header name"),
    "trailing-flags": ("/^x-amz-/i", "takes nothing after the pattern"),
    "inverted": ("/^x-amz-/ [I]", r"does not support \[I\]"),
}


@pytest.mark.parametrize(("pattern", "reason"), BAD_PATTERNS.values(), ids=BAD_PATTERNS.keys())
def test_header_rewrite_rm_header_bad_regex(ats_factory: ATSFactory, pattern: str, reason: str) -> None:
    """A malformed rm-header pattern in a remap rule stops Traffic Server from starting.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param pattern: The malformed rm-header argument, with any modifiers.
    :param reason: Regular expression for the error that names why it is rejected.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    ats.write_config_file("bad_regex.conf", f"cond %{{SEND_RESPONSE_HDR_HOOK}}\n  rm-header {pattern}\n")
    ats.remap_config.add_line("map http://bad.example.com/ http://127.0.0.1/ "
                              "@plugin=header_rewrite.so @pparam=bad_regex.conf")
    ats.expect_start_failure(f"failed to initialize operator rm-header: .*{reason}")
    ats.start()
