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
"""Helpers for tests of ssl_multicert lines that hold both an RSA and an EC certificate."""

import subprocess
from collections.abc import Iterable
from pathlib import Path

from tools.uranium.services import ATS, CommandResult

SSL_DIRECTORY = Path(__file__).parent / "ssl"

# s_client options that restrict a client to one key type. TLS 1.2 also needs a matching cipher,
# since there the cipher suite names the certificate's key type.
CLIENT_OPTIONS = {
    "ecdsa": {
        "tls1_2": "-sigalgs ecdsa_secp256r1_sha256 -cipher ECDHE-ECDSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs ecdsa_secp256r1_sha256",
    },
    "rsa": {
        "tls1_2": "-sigalgs rsa_pss_rsae_sha256 -cipher ECDHE-RSA-AES128-GCM-SHA256",
        "tls1_3": "-sigalgs rsa_pss_rsae_sha256",
    },
}

# Server cipher list that lets each TLS 1.2 client above complete a handshake.
SERVER_CIPHER_SUITE = "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256"


def run_openssl(*arguments: str | Path) -> str:
    """Run an openssl command, failing the test if it fails, and return its standard output.

    :param arguments: Arguments after "openssl".
    """

    result = subprocess.run(["openssl", *map(str, arguments)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, f"openssl {' '.join(map(str, arguments))} failed: {result.stderr}"
    return result.stdout


def s_client_supports(option: str) -> bool:
    """Return whether the openssl s_client on the path accepts @a option.

    :param option: s_client option, with its leading dash.
    """

    help_text = subprocess.run(["openssl", "s_client", "-help"], capture_output=True, text=True, check=False)
    return option in help_text.stdout + help_text.stderr


def configure_dual_lines(ats: ATS, *lines: tuple[str, Iterable[Path]], **line_options: str | int) -> None:
    """Serve each line's certificates from one ssl_multicert line, with the server settings every client here needs.

    :param ats: Traffic Server instance, not yet started.
    :param lines: Each line's dest_ip and its PEM certificates, each with its key beside it in a .key file.
    :param line_options: Further ssl_multicert settings for every line, such as ssl_rpk_enabled.
    """

    entries = []
    for dest_ip, line_certificates in lines:
        certificates = list(line_certificates)
        for certificate in certificates:
            ats.copy_to_ssl(certificate, certificate.with_suffix(".key"))
        entries.append(
            {
                "dest_ip": dest_ip,
                "ssl_cert_name": ",".join(certificate.name for certificate in certificates),
                "ssl_key_name": ",".join(certificate.with_suffix(".key").name for certificate in certificates),
                **line_options,
            }
        )
    ats.set_ssl_multicert_yaml({"ssl_multicert": entries})
    ats.records.update(
        {
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.cipher_suite": SERVER_CIPHER_SUITE,
        }
    )


def issue_certificate(
    directory: Path,
    name: str,
    key_type: str,
    issuer: Path,
    issuer_key: Path,
    serial: int,
    *,
    common_name: str = "server.example.com",
    ocsp_url: str | None = None,
) -> Path:
    """Issue a certificate whose subject alternative name is server.example.com, with its key beside it in a .key file.

    :param directory: Directory that receives the certificate, its key, and the request and extension files.
    :param name: File name of the certificate without its extension.
    :param key_type: "rsa" for an RSA 2048 key, "ec" for a P-256 key.
    :param issuer: PEM certificate of the issuing CA.
    :param issuer_key: Private key of the issuing CA.
    :param serial: Serial number of the certificate.
    :param common_name: Common name of the certificate's subject.
    :param ocsp_url: OCSP responder URL put in the certificate's authority information access, if any.
    :return: The PEM certificate.
    """

    directory.mkdir(parents=True, exist_ok=True)
    certificate = directory / f"{name}.pem"
    key = certificate.with_suffix(".key")
    request = directory / f"{name}.csr"
    extensions = directory / f"{name}.ext"
    lines = ["basicConstraints=CA:FALSE", "subjectAltName=DNS:server.example.com"]
    if ocsp_url is not None:
        lines.append(f"authorityInfoAccess=OCSP;URI:{ocsp_url}")
    extensions.write_text("\n".join(lines) + "\n")
    key_options = {"rsa": ("rsa:2048",), "ec": ("ec", "-pkeyopt", "ec_paramgen_curve:P-256")}[key_type]
    run_openssl("req", "-new", "-newkey", *key_options, "-nodes", "-keyout", key, "-subj", f"/CN={common_name}", "-out", request)
    run_openssl(
        "x509",
        "-req",
        "-in",
        request,
        "-CA",
        issuer,
        "-CAkey",
        issuer_key,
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


def ocsp_response(certificate: Path, issuer: Path, response: Path) -> Path:
    """Write a good OCSP response for @a certificate, signed by the OCSP test responder, to @a response.

    :param certificate: PEM certificate the response covers.
    :param issuer: PEM certificate of the CA that issued @a certificate; it must have issued the responder too.
    :param response: File that receives the DER response; its directory also receives the index and the request.
    :return: @a response.
    """

    index = response.with_suffix(".index")
    index.write_text(f"V\t491231235959Z\t\t{serial_of(certificate)}\tunknown\t/CN=server.example.com\n")
    request = response.with_suffix(".req")
    run_openssl("ocsp", "-issuer", issuer, "-cert", certificate, "-no_nonce", "-reqout", request)
    run_openssl(
        "ocsp",
        "-index",
        index,
        "-CA",
        issuer,
        "-rsigner",
        SSL_DIRECTORY / "responder.ocsp.pem",
        "-rkey",
        SSL_DIRECTORY / "responder.ocsp.key",
        "-reqin",
        request,
        "-respout",
        response,
        "-ndays",
        "1",
    )
    return response


def serial_of(certificate: Path) -> str:
    """Return the serial number of @a certificate as OpenSSL prints it in OCSP responses.

    :param certificate: PEM certificate file.
    """

    return run_openssl("x509", "-in", certificate, "-noout", "-serial").strip().removeprefix("serial=")


def certificate_body(certificate: Path) -> str:
    """Return the first PEM certificate in @a certificate up to its END line.

    :param certificate: PEM certificate file.
    """

    content = certificate.read_text()
    return content[content.index("-----BEGIN CERTIFICATE-----") : content.index("-----END CERTIFICATE-----")]


def s_client(ats: ATS, version: str, client: str, options: str = "", *, stdin: str = "</dev/null") -> CommandResult:
    """Run openssl s_client against Traffic Server's TLS port as @a client.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option without the leading dash.
    :param client: Key in CLIENT_OPTIONS naming the key type the client accepts.
    :param options: Further s_client options.
    :param stdin: Shell text that supplies s_client's standard input: a redirection, or a pipeline ending in "|".
    """

    command = f"openssl s_client -connect 127.0.0.1:{ats.https_port} -{version} {CLIENT_OPTIONS[client][version]} {options}"
    script = f"{stdin} {command}" if stdin.endswith("|") else f"{command} {stdin}"
    return ats.run_shell(script)
