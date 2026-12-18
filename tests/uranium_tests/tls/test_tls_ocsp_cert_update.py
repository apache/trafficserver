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
"""TSSslServerCertUpdate replaces the line's certificate of the new certificate's key type, the new certificate gets its own
OCSP stapling, not the replaced certificate's, and a name only some of the line's certificates have is not served the others
after an update."""

import os
import re
import subprocess
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, wait_for_file_lines

SSL_DIRECTORY = Path(__file__).parent / "ssl"
ORIGINAL = SSL_DIRECTORY / "server.ocsp.pem"
OCSP_CA = SSL_DIRECTORY / "ca.ocsp.pem"
# Each client accepts only one key type's certificate.
CLIENT_OPTIONS = {
    "rsa": {"tls1_2": "-sigalgs rsa_pss_rsae_sha256", "tls1_3": "-sigalgs rsa_pss_rsae_sha256"},
    "ecdsa": {
        "tls1_2": "-sigalgs ecdsa_secp256r1_sha256 -cipher ECDHE-ECDSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs ecdsa_secp256r1_sha256",
    },
}


# The error for an update whose key algorithm differs from the one the configuration has for the name.
KEY_ALGORITHM_CHANGED = (
    r"has a \S+ key, but the line's certificate for the name has a \S+ key, and an update has to keep the key algorithm"
)
# The error for an update with a certificate of a key type the line has none of.
NO_CERTIFICATE_OF_KEY_TYPE = r"the entry for \S+ has no certificate of the update's key type"


def openssl(*arguments: str | Path) -> str:
    """Run openssl and return its standard output, failing the test with its standard error if it fails.

    :param arguments: Arguments after the openssl command name.
    """

    result = subprocess.run(["openssl", *map(str, arguments)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr
    return result.stdout


def serial_of(certificate: Path) -> str:
    """Return the serial number of @a certificate as OpenSSL prints it in an OCSP response.

    :param certificate: PEM certificate.
    """

    return openssl("x509", "-in", certificate, "-noout", "-serial").strip().partition("=")[2]


def issue(
    directory: Path,
    name: str,
    key_options: tuple[str, ...],
    serial: int,
    hosts: tuple[str, ...] = ("server.example.com",),
    key: Path | None = None,
) -> Path:
    """Issue a certificate from the OCSP test CA, naming a responder nothing answers at.

    :param directory: Directory that receives the certificate, its key and intermediate files.
    :param name: File name of the certificate without its extension; a new key is beside it in a .key file.
    :param key_options: openssl req -newkey arguments for a new key; unused when @a key is given.
    :param serial: Serial number of the certificate.
    :param hosts: Names the certificate covers; the first is also its common name.
    :param key: Existing key to certify instead of a new one.
    :return: The PEM certificate.
    """

    request = directory / f"{name}.csr"
    extensions = directory / f"{name}.ext"
    certificate = directory / f"{name}.pem"
    alt_names = ",".join(f"DNS:{host}" for host in hosts)
    extensions.write_text(
        f"basicConstraints=CA:FALSE\nsubjectAltName={alt_names}\nauthorityInfoAccess=OCSP;URI:http://127.0.0.1:1\n"
    )
    if key is None:
        key_arguments: tuple[str | Path, ...] = ("-newkey", *key_options, "-nodes", "-keyout", directory / f"{name}.key")
    else:
        key_arguments = ("-key", key)
    openssl("req", "-new", *key_arguments, "-subj", f"/CN={hosts[0]}", "-out", request)
    openssl(
        "x509",
        "-req",
        "-in",
        request,
        "-CA",
        OCSP_CA,
        "-CAkey",
        OCSP_CA.with_suffix(".key"),
        "-set_serial",
        str(serial),
        "-days",
        "1",
        "-extfile",
        extensions,
        "-out",
        certificate,
    )
    return certificate


def replacement_file(certificate: Path) -> Path:
    """Write @a certificate followed by its key into one file, which is how TSSslServerCertUpdate reads them.

    :param certificate: PEM certificate with its key beside it in a .key file.
    """

    replacement = certificate.with_name("replacement.pem")
    replacement.write_text(certificate.read_text() + certificate.with_suffix(".key").read_text())
    return replacement


def ocsp_response(certificate: Path, response: Path) -> Path:
    """Write a good OCSP response for @a certificate, signed by the OCSP test responder, to @a response.

    :param certificate: PEM certificate issued by OCSP_CA.
    :param response: Path of the DER response to write.
    """

    index = response.with_suffix(".index")
    index.write_text(f"V\t491231235959Z\t\t{serial_of(certificate)}\tunknown\t/CN=server.example.com\n")
    request = response.with_suffix(".request")
    openssl("ocsp", "-issuer", OCSP_CA, "-cert", certificate, "-no_nonce", "-reqout", request)
    openssl(
        "ocsp",
        "-index",
        index,
        "-CA",
        OCSP_CA,
        "-rsigner",
        SSL_DIRECTORY / "responder.ocsp.pem",
        "-rkey",
        SSL_DIRECTORY / "responder.ocsp.key",
        "-ndays",
        "1",
        "-reqin",
        request,
        "-respout",
        response,
    )
    return response


def start_ats(
    ats_factory: ATSFactory,
    certificates: list[Path],
    responses: list[Path],
    secret_loader: bool = False,
    chains: list[Path] | None = None,
) -> ATS:
    """Start Traffic Server with one line holding @a certificates and their prefetched @a responses, and cert_update.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param certificates: PEM certificates of the line, each with its key beside it in a .key file.
    :param responses: DER OCSP response for each certificate, in the same order.
    :param secret_loader: Also load the line's certificates and keys as secrets through ssl_secret_load_test, which reloads a
        secret when its file in the SSL directory changes.
    :param chains: ssl_ca_name file for each certificate, in the same order, or None for none.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    if not ats.plugin_exists("cert_update.so"):
        pytest.skip("cert_update.so was not built")
    ats.copy_to_ssl(
        OCSP_CA, *certificates, *(certificate.with_suffix(".key") for certificate in certificates), *responses, *(chains or [])
    )
    ats.ssl_multicert_config.add_lines(
        [
            "ssl_multicert:",
            '  - dest_ip: "*"',
            f"    ssl_cert_name: {','.join(certificate.name for certificate in certificates)}",
            f"    ssl_key_name: {','.join(certificate.with_suffix('.key').name for certificate in certificates)}",
            f"    ssl_ocsp_name: {','.join(response.name for response in responses)}",
            *([f"    ssl_ca_name: {','.join(chain.name for chain in chains)}"] if chains else []),
        ]
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert_chain.filename": OCSP_CA.name,
            "proxy.config.ssl.ocsp.enabled": 1,
            "proxy.config.ssl.ocsp.response.path": str(ats.ssl_directory),
            # The prefetched responses stay fresh for the whole test.
            "proxy.config.ssl.ocsp.cache_timeout": 3600,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "cert_update",
        }
    )
    ats.plugin_config.add_line("cert_update.so")
    if secret_loader:
        ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_secret_load_test.so")
        ats.plugin_config.add_line("ssl_secret_load_test.so")
        ats.records.update(
            {
                # The plugin reads a secret named <directory>/<file> from <directory>/ssl/<file>.
                "proxy.config.ssl.server.cert.path": str(ats.ssl_directory.parent),
                "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory.parent),
                "proxy.config.ssl.server.cert_chain.filename": str(ats.ssl_directory / OCSP_CA.name),
                "proxy.config.diags.debug.tags": "cert_update|ssl_secret_load_test",
            }
        )
    # The new certificate has no response yet, and nothing answers at its responder, so the refresh that runs after
    # startup fails to fetch one.
    ats.allow_errors(r"ssl_callback_ocsp_stapling: failed to get certificate status for .*replacement\.pem")
    ats.allow_errors(r"(failed to (get|parse) a response from OCSP server|OCSP request was timed out); uri=http://127\.0\.0\.1:1")
    ats.allow_errors(r"stapling_refresh_response: failed to refresh OCSP response")
    ats.allow_errors(r"Failed to refresh OCSP for .*replacement\.pem certificate")
    ats.start()
    return ats


def update_certificate(ats: ATS, replacement: Path) -> None:
    """Replace the line's certificate of @a replacement's key type through cert_update, and wait for its stapling setup.

    :param ats: The running Traffic Server.
    :param replacement: File holding the new certificate followed by its key.
    """

    result = ats.traffic_ctl("plugin", "msg", "cert_update.server", str(replacement))
    assert result.returncode == 0, result.output
    wait_for_file_lines(ats.traffic_out, "Successfully updated server cert", 1)
    wait_for_file_lines(ats.diags_log, re.escape(f"successfully initialized stapling for {replacement}"), 1)


def update_certificate_refused(ats: ATS, replacement: Path, reason: str = KEY_ALGORITHM_CHANGED) -> None:
    """Ask cert_update to replace the line's certificate with @a replacement, and wait for Traffic Server to refuse it.

    :param ats: The running Traffic Server.
    :param replacement: File holding the new certificate followed by its key.
    :param reason: Regular expression for the part of the error that says why the update was refused.
    """

    ats.allow_errors(reason)
    result = ats.traffic_ctl("plugin", "msg", "cert_update.server", str(replacement))
    assert result.returncode == 0, result.output
    wait_for_file_lines(ats.traffic_out, f"Failed to update server cert with {re.escape(str(replacement))}", 1)
    wait_for_file_lines(ats.diags_log, reason, 1)


def stapled_serial(ats: ATS, version: str, client: str) -> tuple[str, str | None]:
    """Connect as @a client asking for an OCSP response; return the certificate received and the serial stapled for it.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS naming the key type the client accepts.
    :return: The server certificate in PEM, and the serial number in the stapled response or None if none was stapled.
    """

    result = ats.run_shell(
        f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} {CLIENT_OPTIONS[client][version]} "
        "-servername server.example.com -status </dev/null"
    )
    assert result.returncode == 0, result.output
    certificate = re.search(
        r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", result.output.split("Server certificate")[-1], re.S
    )
    assert certificate is not None, result.output
    serial = re.search(r"^\s*Serial Number: ([0-9A-F]+)$", result.output, re.MULTILINE)
    return certificate.group(0), serial.group(1) if serial else None


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_ocsp_cert_update(ats_factory: ATSFactory, version: str) -> None:
    """After the certificate is replaced, the replaced certificate's response is not stapled with the new one.

    The new certificate's responder never answers, so no response is stapled at all.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    replacement = replacement_file(issue(ats_factory.run_directory, "new-rsa", ("rsa:2048",), 0x6B2))
    ats = start_ats(ats_factory, [ORIGINAL], [SSL_DIRECTORY / "ocsp_response.der"])

    _, serial = stapled_serial(ats, version, "rsa")
    assert serial == serial_of(ORIGINAL), f"the original certificate's response was not stapled: {serial}"

    update_certificate(ats, replacement)
    certificate, serial = stapled_serial(ats, version, "rsa")
    assert certificate.strip() in replacement.read_text(), f"the update did not take effect: {certificate}"
    assert serial is None, f"a response for serial {serial} was stapled with the new certificate"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_ocsp_cert_update_keeps_other_certificate(ats_factory: ATSFactory, version: str) -> None:
    """On an RSA+EC line, replacing the RSA certificate keeps the EC certificate and its stapling.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-rsa", ("rsa:2048",), 0x6B2))
    ats = start_ats(ats_factory, [ORIGINAL, ec], [SSL_DIRECTORY / "ocsp_response.der", ocsp_response(ec, directory / "ec.der")])

    update_certificate(ats, replacement)
    certificate, serial = stapled_serial(ats, version, "rsa")
    assert certificate.strip() in replacement.read_text(), f"the RSA-only client did not get the new certificate: {certificate}"
    assert serial is None, f"a response for serial {serial} was stapled with the new certificate"
    certificate, serial = stapled_serial(ats, version, "ecdsa")
    assert certificate.strip() in ec.read_text(), f"the ECDSA-only client did not get the EC certificate: {certificate}"
    assert serial == serial_of(ec), f"the EC certificate's response was not stapled after the RSA one was replaced: {serial}"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_replaces_ec_certificate(ats_factory: ATSFactory, version: str) -> None:
    """On an RSA+EC line, replacing the EC certificate gives ECDSA clients the new one and keeps the RSA certificate.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E2))
    ats = start_ats(ats_factory, [ORIGINAL, ec], [SSL_DIRECTORY / "ocsp_response.der", ocsp_response(ec, directory / "ec.der")])

    update_certificate(ats, replacement)
    certificate, serial = stapled_serial(ats, version, "ecdsa")
    assert certificate.strip() in replacement.read_text(), f"the ECDSA-only client did not get the new certificate: {certificate}"
    assert serial is None, f"a response for serial {serial} was stapled with the new certificate"
    certificate, serial = stapled_serial(ats, version, "rsa")
    assert certificate.strip() in ORIGINAL.read_text(), f"the RSA-only client did not get the RSA certificate: {certificate}"
    assert serial == serial_of(ORIGINAL), f"the RSA certificate's response was not stapled after the EC one was replaced: {serial}"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_ec_only_line(ats_factory: ATSFactory, version: str) -> None:
    """A line whose only certificate is EC can have it replaced.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E2))
    ats = start_ats(ats_factory, [ec], [ocsp_response(ec, directory / "ec.der")])

    update_certificate(ats, replacement)
    certificate, serial = stapled_serial(ats, version, "ecdsa")
    assert certificate.strip() in replacement.read_text(), f"the update did not take effect: {certificate}"
    assert serial is None, f"a response for serial {serial} was stapled with the new certificate"


def test_tls_cert_update_refuses_key_type_the_line_lacks(ats_factory: ATSFactory) -> None:
    """Where each certificate of a line has a context of its own, an EC certificate does not replace the certificate of an
    RSA-only line, which keeps being served.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    if "BoringSSL" not in ats_factory.tls_library():
        pytest.skip("OpenSSL builds serve all of a line's certificates from one context and add the certificate beside the RSA one")
    directory = ats_factory.run_directory
    replacement = replacement_file(issue(directory, "new-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E2))
    ats = start_ats(ats_factory, [ORIGINAL], [SSL_DIRECTORY / "ocsp_response.der"])

    update_certificate_refused(ats, replacement, NO_CERTIFICATE_OF_KEY_TYPE)
    certificate, serial = stapled_serial(ats, "tls1_3", "rsa")
    assert certificate.strip() in ORIGINAL.read_text(), f"the RSA-only client did not get the original certificate: {certificate}"
    assert serial == serial_of(ORIGINAL), f"the original certificate's response was not stapled: {serial}"


def certificate_body(certificate: Path) -> str:
    """Return the first PEM certificate in @a certificate, through its END line.

    :param certificate: PEM file.
    """

    text = certificate.read_text()
    end = "-----END CERTIFICATE-----"
    return text[text.index("-----BEGIN CERTIFICATE-----") : text.index(end) + len(end)]


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_keeps_replaced_certificate_chain(ats_factory: ATSFactory, version: str) -> None:
    """On an RSA+EC line, the new RSA certificate is sent with the RSA certificate's ssl_ca_name chain, not the EC one's.

    Each chain file is an unrelated CA certificate that only marks which chain a client receives. The EC certificate comes
    last on the line.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa_chain = SSL_DIRECTORY / "aaa-ca.pem"
    ec_chain = SSL_DIRECTORY / "bbb-ca.pem"
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-rsa", ("rsa:2048",), 0x6B2))
    ats = start_ats(
        ats_factory,
        [ORIGINAL, ec],
        [SSL_DIRECTORY / "ocsp_response.der", ocsp_response(ec, directory / "ec.der")],
        chains=[rsa_chain, ec_chain],
    )

    update_certificate(ats, replacement)
    assert_sent_with_chain(ats, version, "server.example.com", replacement, rsa_chain, ec_chain)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_keeps_chain_for_name_of_one_certificate(ats_factory: ATSFactory, version: str) -> None:
    """For a name only the RSA certificate of an RSA+EC line has, the new RSA certificate keeps the RSA certificate's chain.

    Such a name gets a context of its own. The EC certificate comes last on the line.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa_chain = SSL_DIRECTORY / "aaa-ca.pem"
    ec_chain = SSL_DIRECTORY / "bbb-ca.pem"
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-rsa", ("rsa:2048",), 0x6B2, ("only-rsa.example.com",)))
    ats = start_ats(
        ats_factory,
        [rsa, ec],
        [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(ec, directory / "ec.der")],
        chains=[rsa_chain, ec_chain],
    )

    update_certificate(ats, replacement)
    assert_sent_with_chain(ats, version, "only-rsa.example.com", replacement, rsa_chain, ec_chain)


def assert_sent_with_chain(ats: ATS, version: str, host: str, certificate: Path, chain: Path, other_chain: Path) -> None:
    """Connect as an RSA-only client asking for @a host, and check it gets @a certificate with @a chain, not @a other_chain.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param host: Server name the client sends.
    :param certificate: File whose first certificate the client should receive.
    :param chain: ssl_ca_name file whose certificate should come with it.
    :param other_chain: ssl_ca_name file whose certificate should not.
    """

    result = ats.run_shell(
        f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} {CLIENT_OPTIONS['rsa'][version]} "
        f"-servername {host} -showcerts </dev/null"
    )
    assert result.returncode == 0, result.output
    assert certificate_body(certificate) in result.output, f"the RSA-only client did not get the new certificate: {result.output}"
    assert certificate_body(chain) in result.output, f"the new certificate was not sent with {chain.name}: {result.output}"
    assert certificate_body(other_chain) not in result.output, (
        f"the new certificate was sent with {other_chain.name}: {result.output}"
    )


def received_certificate(ats: ATS, version: str, host: str) -> str:
    """Connect as a client that accepts RSA and EC certificates, asking for @a host, and return the certificate it gets.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param host: Server name the client sends.
    :return: The server certificate in PEM.
    """

    result = ats.run_shell(f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} -servername {host} </dev/null")
    assert result.returncode == 0, result.output
    certificate = re.search(
        r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", result.output.split("Server certificate")[-1], re.S
    )
    assert certificate is not None, result.output
    return certificate.group(0)


def ecdsa_only_connects(ats: ATS, version: str, host: str) -> bool:
    """Return whether a client that accepts only ECDSA certificates completes a handshake asking for @a host.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param host: Server name the client sends.
    """

    result = ats.run_shell(
        f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} {CLIENT_OPTIONS['ecdsa'][version]} -servername {host} "
        "</dev/null"
    )
    return result.returncode == 0


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_keeps_name_of_one_certificate_to_it(ats_factory: ATSFactory, version: str) -> None:
    """A name only the RSA certificate of an RSA+EC line has is not served the EC certificate after an update, and a client
    that could use either gets the new RSA one.

    BoringSSL builds give each certificate a context of its own, so this passes there with or without the fix.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    replacement = replacement_file(issue(directory, "new-rsa", ("rsa:2048",), 0x6B2, ("only-rsa.example.com",)))
    ats = start_ats(ats_factory, [rsa, ec], [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(ec, directory / "ec.der")])

    assert ecdsa_only_connects(ats, version, "server.example.com"), (
        "the ECDSA-only client could not connect to a name both certificates have"
    )
    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in rsa.read_text(), f"before the update, the name was not served its certificate: {certificate}"
    assert not ecdsa_only_connects(ats, version, "only-rsa.example.com"), (
        "before the update, the name was served the EC certificate"
    )
    update_certificate(ats, replacement)
    assert not ecdsa_only_connects(ats, version, "only-rsa.example.com"), "after the update, the name was served the EC certificate"
    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in replacement.read_text(), (
        f"after the update, the name was not served the new certificate: {certificate}"
    )


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_keeps_rotated_out_name_to_its_certificate(ats_factory: ATSFactory, version: str) -> None:
    """A name only the RSA certificate of an RSA+EC line has keeps that certificate's context after a secret rotation drops
    the name from it, and an update of the name is still not served the EC certificate.

    A rotation updates the names the line's current certificates have and leaves the others as they were, so the name keeps
    a context although none of the line's current certificates has it. BoringSSL builds give each certificate a context of
    its own, so this passes there with or without the fix.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    # Only the line's certificate file is rotated, so the key it is loaded with stays the line's RSA key.
    rotated = issue(directory, "rotated-rsa", (), 0x6B3, key=rsa.with_suffix(".key"))
    replacement = replacement_file(issue(directory, "new-rsa", ("rsa:2048",), 0x6B2, ("only-rsa.example.com",)))
    ats = start_ats(
        ats_factory,
        [rsa, ec],
        [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(ec, directory / "ec.der")],
        secret_loader=True,
    )

    # The rotation rebuilds the line's contexts with its prefetched responses, which must match the rotated certificate.
    ocsp_response(rotated, ats.ssl_directory / "rsa.der")
    line_rsa = ats.ssl_directory / rsa.name
    staged = line_rsa.with_name("rotated.pem")
    staged.write_text(rotated.read_text())
    # The plugin reloads a secret whose modification time, in whole seconds, is later than when it loaded it. The file is
    # replaced in one step so that the plugin reloads it once.
    modified = line_rsa.stat().st_mtime + 60
    os.utime(staged, (modified, modified))
    os.replace(staged, line_rsa)
    wait_for_file_lines(ats.traffic_out, rf"updated cert for secret .*/{re.escape(rsa.name)}$", 1)

    certificate, _ = stapled_serial(ats, version, "rsa")
    assert certificate.strip() in rotated.read_text(), f"the rotation did not take effect: {certificate}"
    assert ecdsa_only_connects(ats, version, "server.example.com"), (
        "after the rotation, the ECDSA-only client could not connect to a name both certificates have"
    )
    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in rsa.read_text(), f"after the rotation, the name was not served its own certificate: {certificate}"
    update_certificate(ats, replacement)
    assert not ecdsa_only_connects(ats, version, "only-rsa.example.com"), "after the update, the name was served the EC certificate"
    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in replacement.read_text(), (
        f"after the update, the name was not served the new certificate: {certificate}"
    )


EC_P256 = ("ec", "-pkeyopt", "ec_paramgen_curve:P-256")
EC_P384 = ("ec", "-pkeyopt", "ec_paramgen_curve:P-384")


def start_one_certificate_names(ats_factory: ATSFactory) -> tuple[ATS, Path, Path]:
    """Start Traffic Server on an RSA+EC line where each certificate has a name the other lacks.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :return: The running Traffic Server, the RSA certificate (the only one with only-rsa.example.com) and the EC certificate
        (the only one with only-ec.example.com).
    """

    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    ec = issue(directory, "line-ec", EC_P256, 0x6E1, ("server.example.com", "only-ec.example.com"))
    ats = start_ats(ats_factory, [rsa, ec], [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(ec, directory / "ec.der")])
    return ats, rsa, ec


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
@pytest.mark.parametrize(
    "name, replacement_key, original",
    (
        pytest.param("only-rsa.example.com", EC_P256, "rsa", id="rsa-name-ec-replacement"),
        pytest.param("only-ec.example.com", ("rsa:2048",), "ec", id="ec-name-rsa-replacement"),
    ),
)
def test_tls_cert_update_refuses_key_algorithm_change_of_one_certificate_name(
    ats_factory: ATSFactory, version: str, name: str, replacement_key: tuple[str, ...], original: str
) -> None:
    """An update that changes the key algorithm of a name only one certificate has is refused, and the name keeps being served
    that certificate on both TLS libraries.

    The library decides what a replacement of another key type does to the certificate it replaces, and the two libraries
    differ, so the update is refused until key types are handled alike.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    :param name: Name only one certificate of the line has.
    :param replacement_key: openssl req -newkey arguments for the replacement certificate's key.
    :param original: Which line certificate has @a name, "rsa" or "ec".
    """

    ats, rsa, ec = start_one_certificate_names(ats_factory)
    served = {"rsa": rsa, "ec": ec}[original]
    replacement = replacement_file(issue(ats_factory.run_directory, "new", replacement_key, 0x6F1, (name,)))

    certificate = received_certificate(ats, version, name)
    assert certificate.strip() in served.read_text(), f"before the update, the name was not served its certificate: {certificate}"
    update_certificate_refused(ats, replacement)
    certificate = received_certificate(ats, version, name)
    assert certificate.strip() in served.read_text(), (
        f"after the refused update, the name was not served its certificate: {certificate}"
    )
    assert certificate.strip() not in replacement.read_text(), "the refused certificate was served"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
@pytest.mark.parametrize(
    "name, replacement_key",
    (
        pytest.param("only-ec.example.com", EC_P384, id="ec-curve-change"),
        pytest.param("only-rsa.example.com", ("rsa:3072",), id="rsa-key-size-change"),
    ),
)
def test_tls_cert_update_allows_same_key_algorithm_for_one_certificate_name(
    ats_factory: ATSFactory, version: str, name: str, replacement_key: tuple[str, ...]
) -> None:
    """An update that keeps the key algorithm of a name only one certificate has, changing only the curve or the key size,
    still replaces that certificate.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    :param name: Name only one certificate of the line has.
    :param replacement_key: openssl req -newkey arguments for the replacement certificate's key.
    """

    ats, _, _ = start_one_certificate_names(ats_factory)
    replacement = replacement_file(issue(ats_factory.run_directory, "new", replacement_key, 0x6F2, (name,)))

    update_certificate(ats, replacement)
    certificate = received_certificate(ats, version, name)
    assert certificate.strip() in replacement.read_text(), (
        f"after the update, the name was not served the new certificate: {certificate}"
    )


def skip_without_ml_dsa(ats_factory: ATSFactory) -> None:
    """Skip the test unless both Traffic Server's TLS library and the openssl client implement ML-DSA certificates.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    def version_of(text: str) -> tuple[int, ...] | None:
        match = re.match(r"OpenSSL (\d+)\.(\d+)", text)
        return tuple(map(int, match.groups())) if match else None

    ats_version = version_of(ats_factory.tls_library())
    client_version = version_of(openssl("version"))
    if ats_version is None or ats_version < (3, 5) or client_version is None or client_version < (3, 5):
        pytest.skip("ML-DSA certificates need OpenSSL 3.5 or newer in both Traffic Server and the openssl client")


@pytest.mark.parametrize(
    "name, replacement_key, original",
    (
        pytest.param("only-mldsa.example.com", ("ML-DSA-44",), "mldsa", id="ml-dsa-65-name-ml-dsa-44-replacement"),
        pytest.param("only-mldsa.example.com", ("rsa:2048",), "mldsa", id="ml-dsa-name-rsa-replacement"),
        pytest.param("only-rsa.example.com", ("ML-DSA-65",), "rsa", id="rsa-name-ml-dsa-replacement"),
    ),
)
def test_tls_cert_update_refuses_ml_dsa_algorithm_change_of_one_certificate_name(
    ats_factory: ATSFactory, name: str, replacement_key: tuple[str, ...], original: str
) -> None:
    """An update that changes the key algorithm of a name only one certificate has is refused when an ML-DSA key is on either
    side, including between two ML-DSA parameter sets, and the name keeps being served that certificate.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Name only one certificate of the line has.
    :param replacement_key: openssl req -newkey arguments for the replacement certificate's key.
    :param original: Which line certificate has @a name, "rsa" or "mldsa".
    """

    skip_without_ml_dsa(ats_factory)
    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    mldsa = issue(directory, "line-mldsa", ("ML-DSA-65",), 0x6D1, ("server.example.com", "only-mldsa.example.com"))
    ats = start_ats(
        ats_factory, [rsa, mldsa], [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(mldsa, directory / "mldsa.der")]
    )
    served = {"rsa": rsa, "mldsa": mldsa}[original]
    replacement = replacement_file(issue(directory, "new", replacement_key, 0x6F3, (name,)))

    certificate = received_certificate(ats, "tls1_3", name)
    assert certificate.strip() in served.read_text(), f"before the update, the name was not served its certificate: {certificate}"
    update_certificate_refused(ats, replacement)
    certificate = received_certificate(ats, "tls1_3", name)
    assert certificate.strip() in served.read_text(), (
        f"after the refused update, the name was not served its certificate: {certificate}"
    )
    assert certificate.strip() not in replacement.read_text(), "the refused certificate was served"


def rotate_certificate(ats: ATS, certificate: Path, rotated: Path) -> None:
    """Replace a certificate of the line and its key with @a rotated and its key, and wait until both are reloaded.

    Needs Traffic Server started with the secret loader.

    :param ats: The running Traffic Server.
    :param certificate: The line's certificate to replace, by the name it has in the SSL directory.
    :param rotated: PEM certificate to replace it with, with its key beside it in a .key file.
    """

    # The plugin reloads the secrets that changed in one scan before it updates any of them, so the new certificate and the new
    # key are loaded together as long as one scan sees both files, which replacing them back to back makes very likely. A secret
    # is reloaded when its modification time, in whole seconds, is later than when it was loaded, and each file is replaced in
    # one step so that it is reloaded once.
    for staged_source, target in (
        (rotated, ats.ssl_directory / certificate.name),
        (rotated.with_suffix(".key"), ats.ssl_directory / certificate.with_suffix(".key").name),
    ):
        staged = target.with_name(f"staged-{target.name}")
        staged.write_text(staged_source.read_text())
        modified = target.stat().st_mtime + 60
        os.utime(staged, (modified, modified))
        os.replace(staged, target)
    for secret in (certificate.name, certificate.with_suffix(".key").name):
        wait_for_file_lines(ats.traffic_out, rf"updated cert for secret .*/{re.escape(secret)}$", 1)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_follows_a_rotation_to_another_key_type(ats_factory: ATSFactory, version: str) -> None:
    """After a secret rotation replaces the certificate of an RSA-only line with an EC one, an EC certificate can replace the
    certificate the line serves.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1)
    rotated = issue(directory, "rotated-ec", EC_P256, 0x6E3)
    replacement = replacement_file(issue(directory, "new-ec", EC_P256, 0x6E2))
    ats = start_ats(ats_factory, [rsa], [ocsp_response(rsa, directory / "rsa.der")], secret_loader=True)

    ocsp_response(rotated, ats.ssl_directory / "rsa.der")
    rotate_certificate(ats, rsa, rotated)
    certificate, _ = stapled_serial(ats, version, "ecdsa")
    assert certificate.strip() in rotated.read_text(), (
        f"after the rotation, the line did not serve the rotated certificate: {certificate}"
    )

    update_certificate(ats, replacement)
    certificate, serial = stapled_serial(ats, version, "ecdsa")
    assert certificate.strip() in replacement.read_text(), f"the update did not take effect: {certificate}"
    assert serial is None, f"a response for serial {serial} was stapled with the new certificate"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_tls_cert_update_refuses_after_rotation_changed_the_algorithm(ats_factory: ATSFactory, version: str) -> None:
    """A name that a secret rotation dropped keeps the certificate it was served, and an update of it is refused if its
    algorithm differs from that certificate's, although it matches the algorithm the configuration now has at the name's
    position.

    The rotation replaces the RSA certificate and its key of an RSA+EC line with an EC certificate that lacks the name. The
    name keeps its earlier RSA context, and an EC replacement for it must not take that context's place.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    directory = ats_factory.run_directory
    rsa = issue(directory, "line-rsa", ("rsa:2048",), 0x6B1, ("server.example.com", "only-rsa.example.com"))
    ec = issue(directory, "line-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E1)
    # The certificate and the key are both replaced, so the line's first certificate becomes an EC one without the name.
    rotated = issue(directory, "rotated-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E3)
    replacement = replacement_file(
        issue(directory, "new-ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"), 0x6E2, ("only-rsa.example.com",))
    )
    ats = start_ats(
        ats_factory,
        [rsa, ec],
        [ocsp_response(rsa, directory / "rsa.der"), ocsp_response(ec, directory / "ec.der")],
        secret_loader=True,
    )

    # The rotation rebuilds the line's contexts with its prefetched responses, which must match the rotated certificate.
    ocsp_response(rotated, ats.ssl_directory / "rsa.der")
    rotate_certificate(ats, rsa, rotated)

    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in rsa.read_text(), (
        f"after the rotation, the name was not served its earlier certificate: {certificate}"
    )

    # The configured certificate at the name's position is EC now, as the replacement is, so only the algorithm of the earlier
    # certificate that the name is still served can be the reason.
    update_certificate_refused(ats, replacement, r"is served with a \S+ key and the update has a \S+ key")

    certificate = received_certificate(ats, version, "only-rsa.example.com")
    assert certificate.strip() in rsa.read_text(), (
        f"after the refused update, the name was not served its certificate: {certificate}"
    )
    assert certificate.strip() not in replacement.read_text(), "the refused certificate was served"
