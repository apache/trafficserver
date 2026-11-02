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
"""Cover HTTP/2 flow-control cases that require bespoke clients."""

from pathlib import Path
import sys

from tools.uranium.services import ATS, ATSFactory, OriginServer, ServiceFactory, wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent


def shrinking_window_configure_ats(ats_factory: ATSFactory, *, _server: OriginServer) -> ATS:
    """Shrink the inbound initial window below what the client is about to send.

    :param _server: Test-local server configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("shrinking-window-ats", enable_tls=True, enable_cache=False)
    ats.allow_errors(r"ERROR: HTTP/2 connection error code=0x03.*recv data cstate.server_rwnd < payload_length")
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
        r"ERROR: HTTP/2 connection error code=0x03.*recv data cstate.server_rwnd < payload_length",
        1,
    )
