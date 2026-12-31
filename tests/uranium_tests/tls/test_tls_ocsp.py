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

from pathlib import Path
import subprocess

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve the request after the client validates the stapled response.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: server.example.com\r\n\r\n", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": ""},
    )
    return origin


def run_openssl(*arguments: str) -> str:
    """Run the openssl command line tool and return its standard output.

    :param arguments: Arguments following the executable name.
    :return: Standard output of the command.
    :raises AssertionError: If the command fails. The message includes the standard error output that a bare
        :class:`subprocess.CalledProcessError` would hide.
    """

    result = subprocess.run(("openssl", *arguments), capture_output=True, text=True, check=False)
    assert result.returncode == 0, f"openssl {' '.join(arguments)} failed: {result.stderr}"
    return result.stdout


def generate_ocsp_response(directory: Path) -> Path:
    """Sign a fresh "good" OCSP response for the server certificate.

    Recent curl versions reject a stapled response whose update time is too old, so the response is signed at test time
    instead of being a checked-in file.

    :param directory: Existing directory that receives the request, index, and response files.
    :return: Path of the DER-encoded response, valid for seven days.
    """

    ssl_directory = TEST_DIRECTORY / "ssl"
    certificate = ssl_directory / "server.ocsp.pem"
    ca = ssl_directory / "ca.ocsp.pem"
    serial = run_openssl("x509", "-in", str(certificate), "-noout", "-serial").strip().removeprefix("serial=")
    index = directory / "ocsp_index.txt"
    index.write_text(f"V\t491231000000Z\t\t{serial}\tunknown\t/CN=server.example.com\n")
    request = directory / "ocsp_request.der"
    response = directory / "ocsp_response.der"
    run_openssl("ocsp", "-issuer", str(ca), "-cert", str(certificate), "-no_nonce", "-reqout", str(request))
    run_openssl(
        "ocsp",
        "-index",
        str(index),
        "-CA",
        str(ca),
        "-rsigner",
        str(ssl_directory / "responder.ocsp.pem"),
        "-rkey",
        str(ssl_directory / "responder.ocsp.key"),
        "-reqin",
        str(request),
        "-respout",
        str(response),
        "-ndays",
        "7",
    )
    return response


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer) -> ATS:
    """Install the certificate, key, chain, and prefetched OCSP response.

    :param _origin: Test-local origin configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(
        "ssl/ca.ocsp.pem",
        "ssl/server.ocsp.pem",
        "ssl/server.ocsp.key",
        generate_ocsp_response(ats_factory.run_directory),
    )
    ats.ssl_multicert_config.add_lines(
        [
            "ssl_multicert:",
            '  - dest_ip: "*"',
            "    ssl_cert_name: server.ocsp.pem",
            "    ssl_key_name: server.ocsp.key",
            "    ssl_ocsp_name: ocsp_response.der",
        ]
    )
    ats.remap_config.add_line(f"map https://server.example.com:{ats.https_port} http://127.0.0.1:{_origin.port}")
    ats.records.update(
        {
            "proxy.config.ssl.server.cert_chain.filename": "ca.ocsp.pem",
            "proxy.config.ssl.ocsp.response.path": str(ats.ssl_directory),
            "proxy.config.ssl.ocsp.enabled": 1,
            "proxy.config.exec_thread.autoconfig.scale": 1.0,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "ssl_ocsp",
        }
    )
    return ats


def test_tls_ocsp(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """ATS staples its configured prefetched OCSP response.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin)

    _origin.start()
    _ats.start()
    result = curl.run(
        (
            f"--verbose --cacert '{str(_ats.ssl_directory / 'ca.ocsp.pem')}' --cert-status --resolve "
            f"'server.example.com:{_ats.https_port}:127.0.0.1' "
            f"'https://server.example.com:{_ats.https_port}/'"
        ),
    )
    assert result.returncode == 0, result.output
