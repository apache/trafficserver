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
"""Cover flow-control cases that require configuration-only or bespoke clients."""

from pathlib import Path
import re
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, OriginServer, ServiceFactory, VerifierServer, wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent


def invalid_flow_control_policy_configure_ats(ats_factory: ATSFactory, *, _case: str) -> ATS:
    """Configure the malformed policy on the direction selected by the case.

    :param _case: Test-local case configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    direction = "out" if _case == "out-h2" else "in"
    ats = ats_factory.create(f"invalid-policy-{_case}", enable_tls=True, disable_log_checks=True)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 3,
            "proxy.config.diags.debug.tags": "http",
            f"proxy.config.http2.flow_control.policy_{direction}": 23,
        }
    )
    return ats


DYNAMIC_WINDOW_SETTINGS_CAP_REPLAY = TEST_DIRECTORY / "replay" / "http2_settings_ack_stall.replay.yaml"


def test_closed_stream_flow_control(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Discarded DATA must replenish the connection window for later requests.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the HTTP-bin origin.
    """
    server = services.httpbin("closed-stream-origin")
    ats = ats_factory.create("closed-stream-ats", enable_tls=True, enable_cache=False)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http2",
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{server.port}")
    server.start()
    ats.start()
    result = ats.run(
        sys.executable,
        TEST_DIRECTORY / "clients" / "h2_closed_stream_window_drain.py",
        str(ats.https_port),
        timeout=20,
    )
    assert result.returncode == 0, result.output
    assert "closed-stream DATA sent=131070" in result.stdout
    assert "stream 3 :status 200" in result.stdout
    wait_for_file_lines(ats.traffic_out, "Send RST_STREAM frame: Error Code: 5", 1)
    wait_for_file_lines(ats.traffic_out, r"Discarded DATA payload_length=\d+", 1)
    ats.stop()
    diagnostics = ats.diags_log.read_text(errors="replace")
    assert not re.search(r"ERROR:|FATAL:|Unrecognized configuration value", diagnostics), diagnostics


def dynamic_window_settings_cap_configure_server(services: ServiceFactory) -> VerifierServer:
    """Create the origin for the custom HTTP/2 client's requests.

    :param services: Factory owning support services and their cleanup.
    """

    return services.verifier_server("settings-cap-origin", DYNAMIC_WINDOW_SETTINGS_CAP_REPLAY)


def dynamic_window_settings_cap_configure_ats(ats_factory: ATSFactory, *, _server: VerifierServer) -> ATS:
    """Enable dynamic windows with only two concurrent inbound streams.

    :param _server: Test-local server configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("settings-cap-ats", enable_tls=True, enable_cache=False, disable_log_checks=True)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http2",
            "proxy.config.http.insert_response_via_str": 2,
            "proxy.config.http2.active_timeout_in": 5,
            "proxy.config.http2.flow_control.policy_in": 2,
            "proxy.config.http2.max_concurrent_streams_in": 2,
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_server.http_port}")
    return ats


@pytest.mark.parametrize("case", ("in-http1-content-length", "in-http1-chunked", "in-h2", "out-h2"))
def test_invalid_http2_flow_control_policy(ats_factory: ATSFactory, case: str) -> None:
    """Malformed policies are rejected for every former origin topology.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param case: Case used by this test step.
    """
    _ats = invalid_flow_control_policy_configure_ats(ats_factory, _case=case)

    _ats.start()
    direction = "out" if case == "out-h2" else "in"
    wait_for_file_lines(_ats.diags_log, rf"ERROR.*proxy.config.http2.flow_control.policy_{direction}", 1)


def test_dynamic_window_settings_cap(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Dynamic flow control caps outstanding unacknowledged SETTINGS frames.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    _server = dynamic_window_settings_cap_configure_server(services)
    _ats = dynamic_window_settings_cap_configure_ats(ats_factory, _server=_server)

    _server.start()
    _ats.start()
    result = _ats.run(
        sys.executable,
        TEST_DIRECTORY / "clients" / "h2_settings_ack_stall.py",
        str(_ats.https_port),
        timeout=20,
    )
    assert result.returncode == 0, result.output
    assert "GOAWAY error_code=4" in result.stdout
    wait_for_file_lines(
        _ats.diags_log,
        r"ERROR: HTTP/2 connection error code=0x04.*send settings too many outstanding SETTINGS frames",
        1,
    )


def shrinking_window_configure_ats(ats_factory: ATSFactory, *, _server: OriginServer) -> ATS:
    """Shrink the inbound initial window below what the client is about to send.

    :param _server: Test-local server configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("shrinking-window-ats", enable_tls=True, enable_cache=False)
    ats.allow_errors(r"ERROR: HTTP/2 connection error code=0x03.*recv data this->local_rwnd < payload_length")
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http2",
            "proxy.config.http2.initial_window_size_in": 32768,
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_server.port}")
    return ats


def test_shrinking_connection_window(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """DATA that overflows the connection window while it shrinks is a FLOW_CONTROL_ERROR.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    _server = services.origin("server-shrinking-window")
    _ats = shrinking_window_configure_ats(ats_factory, _server=_server)

    _server.start()
    _ats.start()
    result = _ats.run(
        sys.executable,
        TEST_DIRECTORY / "clients" / "h2_shrinking_window_violation.py",
        str(_ats.https_port),
        timeout=20,
    )
    assert result.returncode == 0, result.output
    assert "GOAWAY error_code=3" in result.stdout
    wait_for_file_lines(
        _ats.diags_log,
        r"ERROR: HTTP/2 connection error code=0x03.*recv data this->local_rwnd < payload_length",
        1,
    )
