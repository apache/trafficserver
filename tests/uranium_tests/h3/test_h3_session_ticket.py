#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under
#  the Apache License, Version 2.0 (the "License"); you may not use
#  this file except in compliance with the License.  You may obtain
#  a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.

from pathlib import Path
import shutil
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory

TEST_DIRECTORY = Path(__file__).parent


def configure_ats(ats_factory: ATSFactory) -> ATS:
    """Configure QUIC and the server ticket key.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_quic=True, enable_cache=False)
    ats.set_startup_timeout(60)
    ats.add_default_ssl_files()
    ats.ssl_multicert_config.add_lines(
        (
            "ssl_multicert:",
            '  - dest_ip: "*"',
            "    ssl_cert_name: server.pem",
            "    ssl_key_name: server.key",
        )
    )
    ticket_file = ats_factory.run_directory / "file.ticket"
    shutil.copy2(TEST_DIRECTORY.parent / "tls" / "file.ticket", ticket_file)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "quic|ssl",
            "proxy.config.quic.server.stateless_retry_enabled": 0,
            "proxy.config.ssl.server.session_ticket.enable": 1,
            "proxy.config.ssl.server.session_ticket.number": 2,
            "proxy.config.ssl.server.ticket_key.filename": str(ticket_file),
        }
    )
    return ats


def test_h3_session_ticket(ats_factory: ATSFactory) -> None:
    """An HTTP/3 connection receives a TLS session ticket, and a later connection resumes the session with it.

    The client is aioquic, a test dependency, so the test doesn't depend on the system's openssl being built with QUIC.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    if not ats_factory.has_feature("TS_USE_QUIC"):
        pytest.skip("ATS was built without QUIC")
    ats = configure_ats(ats_factory)
    ats.start()

    result = ats.run(sys.executable, TEST_DIRECTORY / "py_h3_client" / "h3_session_ticket.py", str(ats.https_port))
    assert result.returncode == 0, result.output
    assert "first connection received a session ticket" in result.output
    assert "second connection resumed the session: True" in result.output
