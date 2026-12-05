#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements. See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership. The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License. You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing,
#  software distributed under the License is distributed on an
#  "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
#  KIND, either express or implied. See the License for the
#  specific language governing permissions and limitations
#  under the License.

from pathlib import Path
import re
import shlex
import subprocess

import pytest

from tools.uranium.services import ATSFactory, ServiceFactory


def _openssl_version(version: str) -> tuple[int, int, int] | None:
    """Return the OpenSSL version tuple from a standard version string."""

    match = re.match(r"OpenSSL (\d+)\.(\d+)\.(\d+)", version)
    return tuple(map(int, match.groups())) if match is not None else None


@pytest.mark.parametrize("parameter_set", ("44", "65", "87"))
def test_tls13_mldsa_server_certificate(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    tmp_path: Path,
    parameter_set: str,
) -> None:
    """Load an ML-DSA certificate through ssl_multicert and complete a TLS 1.3 handshake.

    The test is scoped to upstream OpenSSL 3.5+, where the default provider and
    libssl implement ML-DSA keys and TLS signature schemes. The test client is
    checked independently because it may use a different TLS library from ATS.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the HTTP origin.
    :param tmp_path: Temporary directory for generated ML-DSA credentials.
    :param parameter_set: NIST ML-DSA parameter set suffix.
    """

    ats_library = _openssl_version(ats_factory.tls_library())
    if ats_library is None or ats_library < (3, 5, 0):
        pytest.skip("ATS must be linked with upstream OpenSSL 3.5 or newer")

    client_version = subprocess.check_output(["openssl", "version"], text=True)
    client_library = _openssl_version(client_version)
    if client_library is None or client_library < (3, 5, 0):
        pytest.skip("the openssl test client must be upstream OpenSSL 3.5 or newer")

    algorithm = f"ML-DSA-{parameter_set}"
    signature_scheme = f"mldsa{parameter_set}"
    key_file = tmp_path / "server.key"
    cert_file = tmp_path / "server.pem"
    config_file = tmp_path / "openssl.cnf"
    config_file.write_text(
        "[req]\n"
        "distinguished_name = subject\n"
        "x509_extensions = v3_ca\n"
        "prompt = no\n"
        "[subject]\n"
        "CN = example.com\n"
        "[v3_ca]\n"
        "basicConstraints = critical,CA:TRUE\n"
        "keyUsage = critical,digitalSignature,keyCertSign\n"
        "subjectAltName = DNS:example.com\n"
    )

    key_result = subprocess.run(
        ["openssl", "genpkey", "-algorithm", algorithm, "-out", str(key_file)],
        capture_output=True,
        text=True,
    )
    assert key_result.returncode == 0, key_result.stderr

    cert_result = subprocess.run(
        [
            "openssl",
            "req",
            "-new",
            "-x509",
            "-key",
            str(key_file),
            "-days",
            "1",
            "-config",
            str(config_file),
            "-out",
            str(cert_file),
        ],
        capture_output=True,
        text=True,
    )
    assert cert_result.returncode == 0, cert_result.stderr

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(cert_file, key_file)
    ats.set_ssl_multicert_yaml({"ssl_multicert": [{"dest_ip": "*", "ssl_cert_name": "server.pem", "ssl_key_name": "server.key"}]})
    origin = services.origin("server")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"},
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}")

    origin.start()
    ats.start()
    request = "GET / HTTP/1.1\\r\\nHost: example.com\\r\\nConnection: close\\r\\n\\r\\n"
    result = ats.run_shell(
        f"printf '%b' {shlex.quote(request)} | openssl s_client -quiet -connect 127.0.0.1:{ats.https_port} "
        f"-servername example.com -tls1_3 -sigalgs {signature_scheme} -verify 5 -verify_return_error "
        f"-verify_hostname example.com -CAfile {shlex.quote(str(cert_file))}"
    )
    assert result.returncode == 0, result.output
    assert "200 OK" in result.stdout, result.output
