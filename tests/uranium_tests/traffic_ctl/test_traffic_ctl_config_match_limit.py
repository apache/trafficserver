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
import time

from tools.uranium.services import ATS, ATSFactory, CommandResult, wait_for_file_lines

# "([a-z.]+)+" can partition a run of letters and dots a great many ways, and the trailing class
# holds characters no record name contains, so the match can never complete. Lookups are case
# insensitive, so the run is ended only by a digit or an underscore, not by capitals. The tail must
# be a character class rather than a literal: PCRE rejects a subject that lacks a required literal
# before any backtracking happens.
BACKTRACKING_PATTERN = '^([a-z.]+)+[~=]'

# One lookup under the cap takes a few milliseconds plus the traffic_ctl start, and the same lookup
# without the cap takes many seconds, so the bound sits well clear of both.
LOOKUP_SECONDS = 2.0


def match(*arguments: str, ats: ATS) -> CommandResult:
    """Run a traffic_ctl lookup and require a bounded run time.

    :param arguments: traffic_ctl arguments.
    :param ats: Running Traffic Server instance.
    """

    began = time.monotonic()
    result = ats.traffic_ctl(*arguments, timeout=120)
    elapsed = time.monotonic() - began
    assert elapsed < LOOKUP_SECONDS, f"the lookup took {elapsed:.1f}s\n{result.output}"
    return result


def test_traffic_ctl_config_match_limit(ats_factory: ATSFactory) -> None:
    """Backtracking is capped for config and metric lookups, and an ordinary lookup still works.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", command="traffic_manager")
    ats.records.update({"proxy.config.diags.debug.enabled": 0})
    ats.start()

    result = match("config", "match", BACKTRACKING_PATTERN, ats=ats)
    assert result.returncode == 0, result.output
    assert "proxy.config." not in result.stdout, result.output

    result = match("metric", "match", BACKTRACKING_PATTERN, ats=ats)
    assert result.returncode == 0, result.output

    # The management server is still responsive, and an ordinary lookup is unaffected.
    result = match("config", "match", "proxy.config.diags.debug.enabled", ats=ats)
    assert result.returncode == 0, result.output
    assert "proxy.config.diags.debug.enabled: 0" in result.stdout, result.output

    # The abandoned names are reported to the operator. Every config name is 21 to 62 characters,
    # so its cap is that length squared held at 1,024 or more: four digits.
    log = wait_for_file_lines(ats.log_directory / "manager.log", "results are incomplete", 1)
    assert re.search("step cap [0-9]{4} for the first of them, scaled to name length up to 50000,", log), log
