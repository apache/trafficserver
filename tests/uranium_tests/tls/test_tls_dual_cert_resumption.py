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
"""Which sessions a client of one key type can resume after a client of the other key type got the session."""

import shlex

import pytest

from tools.uranium.services import ATSFactory
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, certificate_body, configure_dual_lines, s_client

CERTIFICATES = {"ecdsa": SSL_DIRECTORY / "signed-foo-ec.pem", "rsa": SSL_DIRECTORY / "signed-foo.pem"}

# Sends a request that makes the server close after its response. s_client runs with -ign_eof and reads until then.
# Without it, s_client stops when its input ends, before it reads the TLS 1.3 session ticket that follows the handshake.
SEND = "printf 'GET / HTTP/1.1\\r\\nHost: foo.com\\r\\nConnection: close\\r\\n\\r\\n' |"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
@pytest.mark.parametrize("line", ["name", "address"])
def test_dual_cert_cross_key_type_resumption(ats_factory: ATSFactory, line: str, version: str) -> None:
    """An RSA-only client offers the session that an ECDSA-only client got from an RSA+EC line.

    Resumption in TLS 1.3 involves no certificate, so the RSA-only client resumes the session. In TLS 1.2 the session's
    ECDHE-ECDSA cipher suite is not in the RSA-only client's list: BoringSSL then completes a full handshake with the RSA
    certificate, and an OpenSSL server aborts the handshake with an illegal_parameter alert.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param line: "name" for a "*" line that clients reach by SNI, "address" for a 127.0.0.1 line that clients
        reach without SNI. There Traffic Server derives the session ticket keys from one certificate of the line, the
        same for every client.
    :param version: s_client protocol option, without the leading dash.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    catch_all = (SSL_DIRECTORY / "signed-san-ec.pem", SSL_DIRECTORY / "signed-san.pem")
    lines = [("*" if line == "name" else "127.0.0.1", tuple(CERTIFICATES.values()))]
    if line == "address":
        # Different certificates on the default line make the certificate checks below fail unless the address line serves.
        lines.append(("*", catch_all))
    configure_dual_lines(ats, *lines)
    ats.records.update({"proxy.config.ssl.server.session_ticket.enable": 1})
    ats.start()

    server_name = "-servername foo.com" if line == "name" else "-noservername"
    session = shlex.quote(str(ats.run_directory / "ecdsa.session"))
    first = s_client(ats, version, "ecdsa", f"{server_name} -sess_out {session} -ign_eof", stdin=SEND)
    assert first.returncode == 0, first.output
    assert certificate_body(CERTIFICATES["ecdsa"]) in first.output, (
        f"the ECDSA-only client did not get the EC certificate: {first.output}"
    )
    assert "\nNew, " in first.output, first.output

    second = s_client(ats, version, "rsa", f"{server_name} -sess_in {session} -ign_eof", stdin=SEND)
    if version == "tls1_3":
        assert second.returncode == 0, second.output
        assert "\nReused, " in second.output, f"the RSA-only client did not resume the session: {second.output}"
    elif "BoringSSL" not in ats.tls_library():
        assert second.returncode != 0, f"the RSA-only client completed a handshake: {second.output}"
        assert "alert illegal parameter" in second.output, f"the RSA-only client got no illegal_parameter alert: {second.output}"
    else:
        assert second.returncode == 0, second.output
        assert "\nNew, " in second.output, f"the RSA-only client resumed the session: {second.output}"
        assert certificate_body(CERTIFICATES["rsa"]) in second.output, (
            f"the RSA-only client did not get the RSA certificate: {second.output}"
        )
