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
"""Responses blocked on HTTP/2 flow control resume when the peer reopens a window, and re-drive only then."""

import sys
from pathlib import Path

import pytest
from tools.uranium.services import ATSFactory, ServiceFactory

from .window_client import LARGE_LENGTH, NOT_WRITE_AVAIL, SMALL_LENGTH, SOCKET_BUFFER, redrive_mismatches

BODY_LENGTH = 200000  # More than the default windows, which the scenarios exhaust.
WATER_MARK = 32768  # slow_reader: proxy.config.http2.default_buffer_water_mark.
SCENARIOS = (
    "stream",
    "connection",
    "settings",
    "negative",
    "negative_update",
    "shared",
    "split",
    "steady",
    "slow_reader",
    "settings_multi",
    "settings_blocked",
    "settings_streams",
    "flapping",
)


@pytest.mark.parametrize("priority", (0, 1), ids=("priority_off", "priority_on"))
@pytest.mark.parametrize("scenario", SCENARIOS)
def test_h2_window_update_redrive(ats_factory: ATSFactory, services: ServiceFactory, scenario: str, priority: int) -> None:
    """Exhaust and reopen stream and connection windows; ATS's re-drive lines must match the client's reopen counts.

    :param ats_factory: Proxy factory.
    :param services: Origin and client factory.
    :param scenario: How the windows are exhausted and reopened; see window_client.py.
    :param priority: proxy.config.http2.stream_priority_enabled.
    """
    origin = services.origin("origin")
    responses = [("/body", BODY_LENGTH, "x"), ("/small", SMALL_LENGTH, "y")]
    if scenario == "slow_reader":
        responses.append(("/large", LARGE_LENGTH, "z"))
    for path, length, fill in responses:
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: window.example\r\n\r\n", "body": ""},
            {"headers": f"HTTP/1.1 200 OK\r\nContent-Length: {length}\r\nConnection: close\r\n\r\n", "body": fill * length},
        )
    ats = ats_factory.create("ts", enable_cache=False)
    ats.records.update(
        {
            "proxy.config.http.server_ports": f"{ats.http_port}:proto=http2",
            "proxy.config.http2.stream_priority_enabled": priority,
            # The scenarios send small WINDOW_UPDATEs and many SETTINGS frames; rate limits are not under test.
            "proxy.config.http2.min_avg_window_update": 0,
            "proxy.config.http2.max_settings_frames_per_minute": -1,
            "proxy.config.http2.max_settings_per_minute": -1,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http2_con",
        }
    )
    if scenario == "slow_reader":
        ats.records.update(
            {
                "proxy.config.net.sock_send_buffer_size_in": SOCKET_BUFFER,
                "proxy.config.http2.default_buffer_water_mark": WATER_MARK,
            }
        )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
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
    log = ats.traffic_out.read_text(errors="replace")
    mismatches = redrive_mismatches(log, result.stdout)
    assert not mismatches, "\n".join(mismatches)
    if scenario == "slow_reader":
        assert NOT_WRITE_AVAIL in log, f"no '{NOT_WRITE_AVAIL}' in traffic.out"
