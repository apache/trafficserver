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

import re
import shlex
import shutil
import subprocess
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, CommandResult, wait_for_file_lines

HOSTNAME = "www.tls.com"
SIGNING_ERROR = rf"\[certifier\] mkcrt: failed to sign certificate for '{re.escape(HOSTNAME)}'"


def find_openssl() -> str:
    """Return the path of the openssl command, or skip the test without one."""

    openssl = shutil.which("openssl")
    if openssl is None:
        pytest.skip("openssl is required")
    return openssl


def generate_key(openssl: str, algorithm: str, path: Path) -> None:
    """Create a private key, or skip the test if OpenSSL does not provide the algorithm.

    :param openssl: Path of the openssl command.
    :param algorithm: Key algorithm name.
    :param path: PEM file to create.
    """

    result = subprocess.run(
        [openssl, "genpkey", "-algorithm", algorithm, "-out", str(path)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if result.returncode != 0:
        pytest.skip(f"openssl does not provide {algorithm}: {result.stderr}")


def generate_ca_certificate(openssl: str, key: Path, path: Path) -> None:
    """Create a self-signed CA certificate.

    :param openssl: Path of the openssl command.
    :param key: PEM private key that signs the certificate.
    :param path: PEM file to create.
    """

    subprocess.run(
        [openssl, "req", "-new", "-x509", "-key", str(key), "-subj", "/CN=certifier test CA", "-days", "1", "-out", str(path)],
        capture_output=True,
        timeout=30,
        check=True,
    )


def create_ats(ats_factory: ATSFactory, ca_certificate: Path, ca_key: Path) -> ATS:
    """Configure a proxy whose certifier plugin signs with the given CA.

    :param ats_factory: Factory owning the proxy.
    :param ca_certificate: PEM certificate of the CA.
    :param ca_key: PEM private key of the CA.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    if not ats.plugin_exists("certifier.so"):
        pytest.skip("certifier.so is required")
    store = ats.config_directory / "certifier-store"
    store.mkdir(parents=True, exist_ok=True)
    serial = ats.config_directory / "ca-serial.txt"
    serial.write_text("1\n")
    ats.copy_to_config(ca_certificate, ca_key)
    ats.plugin_config.add_line(
        f"certifier.so --store={store} --max=10"
        f" --sign-cert={ats.config_directory / ca_certificate.name}"
        f" --sign-key={ats.config_directory / ca_key.name}"
        f" --sign-serial={serial}"
    )
    return ats


def connect(ats: ATS, openssl: str, options: str = "") -> CommandResult:
    """Complete a TLS handshake for the test hostname and report the peer certificate.

    :param ats: Running proxy.
    :param openssl: Path of the openssl command.
    :param options: Further s_client options, quoted for the shell.
    """

    return ats.run_shell(
        f"timeout 10 {shlex.quote(openssl)} s_client -connect 127.0.0.1:{ats.https_port} "
        f"-servername {HOSTNAME} {options} </dev/null"
    )


@pytest.mark.parametrize("algorithm", ("Ed25519", "ML-DSA-65"))
def test_certifier_signs_with_digestless_ca_key(ats_factory: ATSFactory, tmp_path: Path, algorithm: str) -> None:
    """Serve a verifiable certificate when the CA key type does not sign a separate digest.

    :param ats_factory: Factory owning the proxy.
    :param tmp_path: Temporary directory for the CA credentials.
    :param algorithm: OpenSSL name of the CA key algorithm.
    """

    openssl = find_openssl()
    ca_key = tmp_path / "ca.key"
    ca_certificate = tmp_path / "ca.cert"
    generate_key(openssl, algorithm, ca_key)
    generate_ca_certificate(openssl, ca_key, ca_certificate)
    ats = create_ats(ats_factory, ca_certificate, ca_key)
    ats.start()

    result = connect(ats, openssl, f"-CAfile {shlex.quote(str(ca_certificate))} -verify_return_error -verify_hostname {HOSTNAME}")
    assert result.returncode == 0, result.output
    assert "Verify return code: 0 (ok)" in result.stdout, result.output


def test_certifier_continues_after_signing_failure(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """Complete the handshake with the default certificate when the CA key cannot sign.

    An X25519 key loads like any other private key but supports key agreement
    only, so every signature with it fails.

    :param ats_factory: Factory owning the proxy.
    :param tmp_path: Temporary directory for the CA credentials.
    """

    openssl = find_openssl()
    certificate_key = tmp_path / "certificate.key"
    ca_key = tmp_path / "ca.key"
    ca_certificate = tmp_path / "ca.cert"
    generate_key(openssl, "Ed25519", certificate_key)
    generate_ca_certificate(openssl, certificate_key, ca_certificate)
    generate_key(openssl, "X25519", ca_key)
    ats = create_ats(ats_factory, ca_certificate, ca_key)
    ats.allow_errors(SIGNING_ERROR)
    ats.start()

    for attempt in (1, 2):
        result = connect(ats, openssl)
        assert result.returncode == 0, result.output
        assert "BEGIN CERTIFICATE" in result.stdout, result.output
        assert "certifier test CA" not in result.stdout, result.output
        wait_for_file_lines(ats.diags_log, SIGNING_ERROR, attempt)
