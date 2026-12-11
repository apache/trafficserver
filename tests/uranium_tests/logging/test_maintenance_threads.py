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

from tools.uranium.services import ATSFactory, wait_for_file_lines


def test_maintenance_threads(ats_factory: ATSFactory) -> None:
    """Periodic maintenance runs on task threads after startup.

    :param ats_factory: Factory for the Traffic Server instance.
    """
    ats = ats_factory.create("maintenance")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "log|server",
            "proxy.config.memory.max_usage": 1099511627776,
        }
    )
    ats.remap_config.add_line("map / http://127.0.0.1:8080")
    ats.start()
    for message in ("in DiagsLogContinuation, checking on diags.log", "memory usage - current rss:"):
        output = wait_for_file_lines(ats.traffic_out, re.escape(message), 1, timeout=30)
        lines = [line for line in output.splitlines() if message in line]
        assert all(re.search(r"\[ET_TASK \d+\]", line) for line in lines), lines
