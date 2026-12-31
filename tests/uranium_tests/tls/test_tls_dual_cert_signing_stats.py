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
"""Full handshakes on an RSA+EC line, with certificates or raw public keys, are counted by the type of the signing key."""

import pytest

from tools.uranium.services import ATSFactory, wait_for_metric
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, certificate_body, configure_dual_lines, s_client, s_client_supports

CERTIFICATES = {"ecdsa": SSL_DIRECTORY / "signed-foo-ec.pem", "rsa": SSL_DIRECTORY / "signed-foo.pem"}
HANDSHAKES = {"ecdsa": 1, "rsa": 2}


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
@pytest.mark.parametrize("credential", ("certificate", "rpk"))
def test_dual_cert_signing_stats(ats_factory: ATSFactory, credential: str, version: str) -> None:
    """One full handshake from an ECDSA-only client and two from an RSA-only client count one and two signatures.

    The counts differ so that counting handshakes under the wrong key type, including swapping the two, gives different
    totals.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param credential: "certificate" for clients that get a certificate, "rpk" for clients that ask for a raw public key.
    :param version: s_client protocol option, without the leading dash.
    """

    if credential == "rpk" and not ats_factory.has_feature("TS_USE_RPK"):
        pytest.skip("ATS was built without raw public key support")
    if credential == "rpk" and not s_client_supports("-enable_server_rpk"):
        pytest.skip("openssl s_client cannot ask for a server raw public key")
    ats = ats_factory.create("ts", enable_tls=True)
    configure_dual_lines(ats, ("*", CERTIFICATES.values()), **({"ssl_rpk_enabled": 1} if credential == "rpk" else {}))
    ats.start()

    for client, certificate in CERTIFICATES.items():
        label = f"{version} {client} client"
        for _ in range(HANDSHAKES[client]):
            if credential == "rpk":
                result = s_client(ats, version, client, "-servername foo.com -enable_server_rpk")
                assert result.returncode == 0, f"{label}: {result.output}"
                assert "Server-to-client raw public key negotiated" in result.output, (
                    f"{label} got no raw public key: {result.output}"
                )
            else:
                result = s_client(ats, version, client, "-servername foo.com")
                assert result.returncode == 0, f"{label}: {result.output}"
                assert certificate_body(certificate) in result.output, f"{label} did not receive {certificate.name}"

    wait_for_metric(ats, "proxy.process.ssl.handshake_sign_ecdsa", HANDSHAKES["ecdsa"])
    wait_for_metric(ats, "proxy.process.ssl.handshake_sign_rsa", HANDSHAKES["rsa"])
    wait_for_metric(ats, "proxy.process.ssl.handshake_sign_other", 0)
