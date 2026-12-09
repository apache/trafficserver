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
"""Certificate selection by destination address follows the key type the client can use."""

import subprocess
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory

SSL_DIRECTORY = Path(__file__).parent / "ssl"
FOO_RSA = SSL_DIRECTORY / "signed-foo.pem"
FOO_EC = SSL_DIRECTORY / "signed-foo-ec.pem"

# s_client options that restrict a client to one key type. TLS 1.2 also needs a matching cipher,
# since there the cipher suite names the certificate's key type.
CLIENT_OPTIONS = {
    "ecdsa": {
        "tls1_2": "-sigalgs ecdsa_secp256r1_sha256 -cipher ECDHE-ECDSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs ecdsa_secp256r1_sha256",
    },
    "ecdsa_p384": {
        "tls1_2": "-sigalgs ecdsa_secp384r1_sha384 -groups P-384 -cipher ECDHE-ECDSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs ecdsa_secp384r1_sha384",
    },
    # A P-384-only client that lists RSA schemes to verify RSA-signed certificates, but can't be served an RSA one: over
    # TLS 1.2 it offers only ECDSA suites, and over TLS 1.3 it lists no RSA-PSS scheme.
    "ecdsa_p384_lists_rsa": {
        "tls1_2": "-groups P-384 -cipher ECDHE-ECDSA-AES128-GCM-SHA256",
        "tls1_3": "-groups P-384 -sigalgs ecdsa_secp384r1_sha384:rsa_pkcs1_sha256:rsa_pkcs1_sha384",
    },
    "rsa": {
        "tls1_2": "-sigalgs rsa_pss_rsae_sha256 -cipher ECDHE-RSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs rsa_pss_rsae_sha256",
    },
    # A client that accepts a P-384 certificate, or an RSA one only with RSA-PSS and SHA-512.
    "p384_or_pss_sha512": {
        "tls1_2": "-sigalgs ecdsa_secp384r1_sha384:rsa_pss_rsae_sha512 -groups P-384 "
        "-cipher ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs ecdsa_secp384r1_sha384:rsa_pss_rsae_sha512",
    },
    # An RSA-only client that accepts RSA-PSS with SHA-512 or SHA-256.
    "pss_sha512_or_sha256": {
        "tls1_2": "-sigalgs rsa_pss_rsae_sha512:rsa_pss_rsae_sha256 -cipher ECDHE-RSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs rsa_pss_rsae_sha512:rsa_pss_rsae_sha256",
    },
    "any": {"tls1_2": "", "tls1_3": ""},
}


# openssl req -newkey arguments for the keys of the generated certificates.
NEW_KEYS = {
    "p384": ["ec", "-pkeyopt", "ec_paramgen_curve:P-384"],
    # Too small for RSA-PSS with SHA-512, which needs 130 bytes (RFC 8017 section 9.1.1).
    "rsa1024": ["rsa:1024"],
}


def generate_certificate(ats_factory: ATSFactory, key: str = "p384", common_name: str = "p384.example.com") -> Path:
    """Generate a self-signed certificate, with its key beside it, in the test's sandbox.

    :param ats_factory: Factory whose sandbox holds the generated files.
    :param key: Key in NEW_KEYS naming the certificate's key.
    :param common_name: The name the certificate is for.
    """

    certificate = ats_factory.run_directory / f"{key}.pem"
    certificate.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            *NEW_KEYS[key],
            "-nodes",
            "-keyout",
            str(certificate.with_suffix(".key")),
            "-out",
            str(certificate),
            "-subj",
            f"/CN={common_name}",
            "-days",
            "1",
        ],
        check=True,
        capture_output=True,
    )
    return certificate


def start_ats(ats_factory: ATSFactory, entries: list[tuple[str, tuple[Path, ...]]]) -> ATS:
    """Start Traffic Server with @a entries, followed by an RSA+EC pair with other names for every other address.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param entries: dest_ip values, where "{port}" stands for the TLS port, each with its PEM certificates; every
        certificate has its key beside it in a .key file.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    catch_all = (SSL_DIRECTORY / "signed-san-ec.pem", SSL_DIRECTORY / "signed-san.pem")
    lines = [*((dest_ip.format(port=ats.https_port), certificates) for dest_ip, certificates in entries), ("*", catch_all)]
    for certificate in {certificate for _, certificates in lines for certificate in certificates}:
        ats.copy_to_ssl(certificate, certificate.with_suffix(".key"))
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {
                    "dest_ip": dest_ip,
                    "ssl_cert_name": ",".join(certificate.name for certificate in certificates),
                    "ssl_key_name": ",".join(certificate.with_suffix(".key").name for certificate in certificates),
                }
                for dest_ip, certificates in lines
            ]
        }
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.cipher_suite": "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256",
        }
    )
    ats.start()
    return ats


def certificate_prefix(certificate: Path) -> str:
    """Return the PEM certificate in @a certificate up to its end marker.

    :param certificate: PEM certificate file.
    """

    content = certificate.read_text()
    return content[: content.index("END CERTIFICATE-----")]


def assert_served(ats: ATS, version: str, client: str, certificate: Path, servername: str | None = None) -> None:
    """Require that a client completes a handshake and receives @a certificate.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS naming the key types the client accepts.
    :param certificate: Certificate file the client must receive.
    :param servername: The server name the client asks for, if any; without one, the address selects the certificate.
    """

    sni = f"-servername {servername}" if servername is not None else "-noservername"
    result = ats.run_shell(
        f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} {sni} {CLIENT_OPTIONS[client][version]} </dev/null"
    )
    label = f"{version} {client} client"
    assert result.returncode == 0, f"{label}: {result.output}"
    assert certificate_prefix(certificate) in result.output, f"{label} did not receive {certificate.name}: {result.output}"


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_address_line_serves_each_key_type(ats_factory: ATSFactory, version: str) -> None:
    """Clients that can use only one key type each get that certificate from an RSA+EC address line.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    ats = start_ats(ats_factory, [("127.0.0.1", (FOO_EC, FOO_RSA))])
    assert_served(ats, version, "ecdsa", FOO_EC)
    assert_served(ats, version, "rsa", FOO_RSA)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_port_line_serves_rsa_client(ats_factory: ATSFactory, version: str) -> None:
    """An RSA-only client gets the RSA certificate of an address and port line, not the EC certificate
    of a line for the address alone.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    ats = start_ats(ats_factory, [("127.0.0.1:{port}", (FOO_RSA,)), ("127.0.0.1", (FOO_EC,))])
    assert_served(ats, version, "rsa", FOO_RSA)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_rsa_address_line_serves_ec_capable_client(ats_factory: ATSFactory, version: str) -> None:
    """A client that can use either key type gets the RSA certificate of an RSA-only address line,
    not the EC certificate of the catch-all line. This also holds without key-type-aware lookup; it
    guards against a lookup that leaves the address when it has no certificate of the client's type.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    ats = start_ats(ats_factory, [("127.0.0.1", (FOO_RSA,))])
    assert_served(ats, version, "any", FOO_RSA)
    assert_served(ats, version, "rsa", FOO_RSA)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_ec_address_line_serves_p384_client(ats_factory: ATSFactory, version: str) -> None:
    """A client that supports only P-384 gets the P-384 certificate of an EC-only address line, not
    the catch-all line. This also holds without key-type-aware lookup; it guards against a lookup that
    leaves the address.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    p384 = generate_certificate(ats_factory)
    ats = start_ats(ats_factory, [("127.0.0.1", (p384,))])
    assert_served(ats, version, "ecdsa_p384", p384)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_ec_port_line_serves_p384_client(ats_factory: ATSFactory, version: str) -> None:
    """A client that supports only P-384 gets the P-384 certificate of an EC-only address and port
    line, not the RSA certificate of a line for the address alone. This also holds without
    key-type-aware lookup; it guards against a lookup that prefers the key type over the more
    specific line.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    p384 = generate_certificate(ats_factory)
    ats = start_ats(ats_factory, [("127.0.0.1:{port}", (p384,)), ("127.0.0.1", (FOO_RSA,))])
    assert_served(ats, version, "ecdsa_p384", p384)


@pytest.mark.parametrize("line", ("127.0.0.1", "127.0.0.1:{port}"))
@pytest.mark.parametrize("client", ("ecdsa_p384", "ecdsa_p384_lists_rsa", "rsa"))
@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_rsa_p384_line_serves_each_key_type(ats_factory: ATSFactory, version: str, client: str, line: str) -> None:
    """On a line with an RSA and a P-384 certificate, a client that supports only P-384 gets the P-384
    certificate, whether or not it lists RSA schemes, and an RSA-only client the RSA one. On BoringSSL
    builds Traffic Server recognizes only P-256 EC support, so it tells the P-384 client from one that
    can use RSA by the suites and schemes it offers.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS.
    :param line: dest_ip of the line, where "{port}" stands for the TLS port.
    """

    p384 = generate_certificate(ats_factory)
    ats = start_ats(ats_factory, [(line, (p384, FOO_RSA))])
    assert_served(ats, version, client, FOO_RSA if client == "rsa" else p384)


@pytest.mark.parametrize("client", ("ecdsa_p384", "ecdsa_p384_lists_rsa", "rsa"))
@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_rsa_p384_name_serves_each_key_type(ats_factory: ATSFactory, version: str, client: str) -> None:
    """With SNI for a name that both an RSA and a P-384 certificate of a line have, a client that
    supports only P-384 gets the P-384 certificate and an RSA-only client the RSA one. The server name
    lookup takes the classification of the client that the address lookup does. The line is for an
    address the client doesn't connect to, so only the name selects it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS.
    """

    p384 = generate_certificate(ats_factory, "p384", "foo.com")
    ats = start_ats(ats_factory, [("127.0.0.2", (p384, FOO_RSA))])
    assert_served(ats, version, client, FOO_RSA if client == "rsa" else p384, "foo.com")


@pytest.mark.parametrize("servername", (None, "foo.com"))
@pytest.mark.parametrize("client", ("p384_or_pss_sha512", "pss_sha512_or_sha256"))
@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_small_rsa_p384_serves_rsa_only_if_its_key_can_sign(
    ats_factory: ATSFactory, version: str, client: str, servername: str | None
) -> None:
    """On a line with a 1024-bit RSA certificate and a P-384 one, a client that accepts either gets the P-384
    certificate when the RSA key is too small for every RSA scheme it lists. An RSA-only client that also lists a scheme
    the key can sign with still gets the RSA certificate. Both the address lookup and the server name lookup are
    covered: with a server name, the line is for an address the client doesn't connect to.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS.
    :param servername: The server name the client asks for, if any.
    """

    # Traffic Server classifies clients only on BoringSSL builds; OpenSSL chooses between the two certificates itself.
    # OpenSSL 3.2 and later also refuse to load a 1024-bit certificate at their default security level.
    if "BoringSSL" not in ats_factory.tls_library():
        pytest.skip("only BoringSSL builds choose the key type of the certificate in Traffic Server")
    p384 = generate_certificate(ats_factory, "p384", "foo.com")
    rsa1024 = generate_certificate(ats_factory, "rsa1024", "foo.com")
    ats = start_ats(ats_factory, [("127.0.0.1" if servername is None else "127.0.0.2", (p384, rsa1024))])
    assert_served(ats, version, client, rsa1024 if client == "pss_sha512_or_sha256" else p384, servername)
