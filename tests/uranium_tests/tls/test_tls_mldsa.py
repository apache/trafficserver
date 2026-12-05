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

import re
import shlex
import shutil
import subprocess
from pathlib import Path

import pytest
from tools.uranium.services import ATSFactory, ServiceFactory

_TEST_HOSTNAME = "example.com"
_TEST_PATHS = ("mldsa", "classic")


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
    """Serve ML-DSA and RSA certificates together and verify TLS 1.3 selection.

    The test is scoped to upstream OpenSSL 3.5+, where the default provider and
    libssl implement ML-DSA keys and TLS signature schemes. It exercises the
    same-host certificate list supported by ssl_multicert.yaml and verifies
    that both an ML-DSA-aware client and a classic RSA client can complete a
    handshake and HTTP request. The test client is checked independently
    because it may use a different TLS library from ATS.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the HTTP origin.
    :param tmp_path: Temporary directory for generated server credentials.
    :param parameter_set: NIST ML-DSA parameter set suffix.
    """

    ats_library = _openssl_version(ats_factory.tls_library())
    if ats_library is None or ats_library < (3, 5, 0):
        pytest.skip("ATS must be linked with upstream OpenSSL 3.5 or newer")

    openssl = shutil.which("openssl")
    if openssl is None:
        pytest.skip("openssl is required to generate certificates and run the TLS client")

    client_version = subprocess.check_output([openssl, "version"], text=True, timeout=10)
    client_library = _openssl_version(client_version)
    if client_library is None or client_library < (3, 5, 0):
        pytest.skip("the openssl test client must be upstream OpenSSL 3.5 or newer")

    config_file = tmp_path / "openssl.cnf"
    config_file.write_text(
        "[req]\n"
        "distinguished_name = subject\n"
        "x509_extensions = server_cert\n"
        "prompt = no\n"
        "[subject]\n"
        f"CN = {_TEST_HOSTNAME}\n"
        "[server_cert]\n"
        "basicConstraints = critical,CA:FALSE\n"
        "keyUsage = critical,digitalSignature\n"
        "extendedKeyUsage = serverAuth\n"
        f"subjectAltName = DNS:{_TEST_HOSTNAME}\n"
    )

    algorithms = {
        "mldsa": f"ML-DSA-{parameter_set}",
        "classic": "RSA",
    }
    certificates: dict[str, tuple[Path, Path]] = {}
    for name, algorithm in algorithms.items():
        key_file = tmp_path / f"server-{name}.key"
        cert_file = tmp_path / f"server-{name}.pem"
        key_result = subprocess.run(
            [openssl, "genpkey", "-algorithm", algorithm, "-out", str(key_file)],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        if name == "mldsa" and key_result.returncode != 0:
            error = key_result.stderr.lower()
            if any(reason in error for reason in ("unsupported", "unknown algorithm", "algorithm not found")):
                pytest.skip(f"the test OpenSSL build does not provide {algorithm}: {key_result.stderr}")
        assert key_result.returncode == 0, f"{algorithm}: {key_result.stderr}"

        cert_result = subprocess.run(
            [
                openssl,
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
            timeout=30,
            check=False,
        )
        assert cert_result.returncode == 0, f"{algorithm}: {cert_result.stderr}"
        certificates[name] = cert_file, key_file

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(*(path for pair in certificates.values() for path in pair))
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {
                    "dest_ip": "*",
                    "ssl_cert_name": ",".join(certificates[name][0].name for name in algorithms),
                    "ssl_key_name": ",".join(certificates[name][1].name for name in algorithms),
                }
            ]
        }
    )
    origin = services.origin("server")
    for path in _TEST_PATHS:
        origin.add_response(
            {
                "headers": (
                    f"GET /{path} HTTP/1.1\r\n"
                    f"Host: {_TEST_HOSTNAME}\r\n"
                    "Connection: close\r\n\r\n"
                )
            },
            {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"},
        )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}")

    origin.start()
    ats.start()

    cases = (
        ("mldsa", f"mldsa{parameter_set}"),
        ("classic", "rsa_pss_rsae_sha256"),
    )
    for path, signature_scheme in cases:
        cert_file = certificates[path][0]
        request = (
            f"GET /{path} HTTP/1.1\\r\\n"
            f"Host: {_TEST_HOSTNAME}\\r\\n"
            "Connection: close\\r\\n\\r\\n"
        )
        result = ats.run_shell(
            f"printf '%b' {shlex.quote(request)} | {shlex.quote(openssl)} s_client -quiet "
            f"-connect 127.0.0.1:{ats.https_port} -servername {_TEST_HOSTNAME} "
            f"-tls1_3 -sigalgs {signature_scheme} -verify 1 -verify_return_error "
            f"-verify_hostname {_TEST_HOSTNAME} -CAfile {shlex.quote(str(cert_file))}"
        )
        assert result.returncode == 0, result.output
        assert "200 OK" in result.stdout, result.output
