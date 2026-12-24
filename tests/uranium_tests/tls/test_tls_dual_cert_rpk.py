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
"""A client that asks for the server's raw public key gets the key of the certificate it can use."""

import re
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, configure_dual_lines, run_openssl, s_client, s_client_supports

CERTIFICATES = {"ecdsa": SSL_DIRECTORY / "signed-foo-ec.pem", "rsa": SSL_DIRECTORY / "signed-foo.pem"}


def public_key_digits(key: Path) -> str:
    """Return the hexadecimal digits of the public key in @a key, as OpenSSL prints them, without separators.

    :param key: PEM private key file.
    """

    text = run_openssl("pkey", "-in", key, "-pubout", "-text_pub", "-noout")
    return printed_key_digits(text)


def printed_key_digits(text: str) -> str:
    """Return the hexadecimal digits of the first public key OpenSSL printed in @a text, without separators.

    :param text: Output that contains a "pub:" (EC) or "Modulus:" (RSA) block of colon-separated bytes.
    """

    match = re.search(r"(?:pub|Modulus):\s*\n((?:\s+[0-9a-f]{2}(?::[0-9a-f]{2})*:?\s*\n)+)", text)
    assert match is not None, f"no public key in: {text}"
    return re.sub(r"[\s:]", "", match.group(1))


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_cert_server_raw_public_key(ats_factory: ATSFactory, version: str) -> None:
    """An ECDSA-only and an RSA-only client that ask for a raw public key each get their key type's key.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    if not ats_factory.has_feature("TS_USE_RPK"):
        pytest.skip("ATS was built without raw public key support")
    if not s_client_supports("-enable_server_rpk"):
        pytest.skip("openssl s_client cannot ask for a server raw public key")
    ats = ats_factory.create("ts", enable_tls=True)
    configure_dual_lines(ats, ("*", CERTIFICATES.values()), ssl_rpk_enabled=1)
    ats.start()

    for client, certificate in CERTIFICATES.items():
        label = f"{version} {client} client"
        result = s_client(ats, version, client, "-servername foo.com -enable_server_rpk")
        assert result.returncode == 0, f"{label}: {result.output}"
        assert "Server-to-client raw public key negotiated" in result.output, f"{label} got no raw public key: {result.output}"
        _, _, raw_key = result.output.partition("Server raw public key")
        assert printed_key_digits(raw_key) == public_key_digits(certificate.with_suffix(".key")), (
            f"{label} did not get the key of {certificate.name}: {result.output}"
        )
