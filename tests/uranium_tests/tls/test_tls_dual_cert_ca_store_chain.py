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
"""Which chain each certificate of an RSA+EC line gets when its files hold only the leaves and the CA store has the rest."""

import pytest

from tools.uranium.services import ATSFactory
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, certificate_body, configure_dual_lines, issue_certificate, s_client

INTERMEDIATE = SSL_DIRECTORY / "intca-sub.pem"
ROOT = SSL_DIRECTORY / "intca-root.pem"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_cert_chain_from_ca_store(ats_factory: ATSFactory, version: str) -> None:
    """An ECDSA-only and an RSA-only client each receive their leaf, followed on OpenSSL builds by the intermediate.

    OpenSSL builds the chain from the context's certificate store when a certificate has none configured. BoringSSL
    does so only when SSL_MODE_NO_AUTO_CHAIN is cleared, which it sets by default and Traffic Server leaves set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory / "certificates"
    certificates = {
        "ecdsa": issue_certificate(directory, "leaf-ec", "ec", INTERMEDIATE, INTERMEDIATE.with_suffix(".key"), 0x2EC),
        "rsa": issue_certificate(directory, "leaf-rsa", "rsa", INTERMEDIATE, INTERMEDIATE.with_suffix(".key"), 0x25A),
    }
    ca_store = directory / "intca-chain.pem"
    ca_store.write_text(INTERMEDIATE.read_text() + ROOT.read_text())

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(ca_store)
    configure_dual_lines(ats, ("*", certificates.values()))
    ats.records.update(
        {
            "proxy.config.ssl.CA.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.CA.cert.filename": ca_store.name,
        }
    )
    ats.start()
    builds_chain = "BoringSSL" not in ats.tls_library()

    for client, certificate in certificates.items():
        label = f"{version} {client} client"
        result = s_client(ats, version, client, "-servername server.example.com -showcerts")
        assert result.returncode == 0, f"{label}: {result.output}"
        assert certificate_body(certificate) in result.output, f"{label} did not receive {certificate.name}: {result.output}"
        received = certificate_body(INTERMEDIATE) in result.output
        assert received == builds_chain, (
            f"{label} {'did not receive' if builds_chain else 'received'} the intermediate: {result.output}"
        )
