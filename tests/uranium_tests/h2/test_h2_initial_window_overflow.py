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
"""A SETTINGS_INITIAL_WINDOW_SIZE change that takes a stream window past 2^31-1 is a FLOW_CONTROL_ERROR."""

import re
import sys
from pathlib import Path

import pytest
from h2.errors import ErrorCodes
from tools.uranium.services import ATSFactory, ServiceFactory

from .window_client import redrive_mismatches

BODY_LENGTH = 200000  # More than the connection window, which the scenarios exhaust before SETTINGS.
OVERFLOW_ERROR = (
    rf"HTTP/2 connection error code=0x{int(ErrorCodes.FLOW_CONTROL_ERROR):02x} .* "
    r"recv settings initial window size overflows a stream window"
)
SCENARIOS = (
    "boundary",
    "overflow",
    "overflow_second",
    "overflow_boundary",
    "overflow_first_of_two",
    "overflow_last_of_two",
    "overflow_connection_open",
)


@pytest.mark.parametrize("priority", (0, 1), ids=("priority_off", "priority_on"))
@pytest.mark.parametrize("scenario", SCENARIOS)
def test_h2_initial_window_overflow(ats_factory: ATSFactory, services: ServiceFactory, scenario: str, priority: int) -> None:
    """Raise a stream window with WINDOW_UPDATE, then SETTINGS_INITIAL_WINDOW_SIZE to exactly 2^31-1 or past it.

    :param ats_factory: Proxy factory.
    :param services: Origin and client factory.
    :param scenario: How the windows are raised; see window_client.py.
    :param priority: proxy.config.http2.stream_priority_enabled.
    """
    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /body HTTP/1.1\r\nHost: window.example\r\n\r\n", "body": ""},
        {"headers": f"HTTP/1.1 200 OK\r\nContent-Length: {BODY_LENGTH}\r\nConnection: close\r\n\r\n", "body": "x" * BODY_LENGTH},
    )
    ats = ats_factory.create("ts", enable_cache=False)
    ats.records.update(
        {
            "proxy.config.http.server_ports": f"{ats.http_port}:proto=http2",
            "proxy.config.http2.stream_priority_enabled": priority,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http2_con",
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
    overflow = scenario.startswith("overflow")
    if overflow:
        ats.allow_errors(OVERFLOW_ERROR)
    origin.start()
    ats.start()
    result = services.process(
        "client",
        [
            sys.executable,
            Path(__file__).with_name("window_client.py"),
            str(ats.http_port),
            scenario,
            str(BODY_LENGTH),
            str(ats.traffic_out),
        ],
    ).run(timeout=30)
    assert result.returncode == 0, result.output
    assert f"verified scenario={scenario}" in result.stdout
    ats.stop()
    diags = ats.diags_log.read_text(errors="replace")
    errors = re.findall(OVERFLOW_ERROR, diags)
    assert len(errors) == int(overflow), f"{len(errors)} overflow errors, expected {int(overflow)}:\n{diags}"
    # The client does not count a rejected SETTINGS, so it must not re-drive.
    mismatches = redrive_mismatches(ats.traffic_out.read_text(errors="replace"), result.stdout)
    assert not mismatches, "\n".join(mismatches)
