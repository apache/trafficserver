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
import shutil
import subprocess
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory
from tools.uranium.services.service_utils import wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent
SSL_DIRECTORY = TEST_DIRECTORY / "ssl"

# Larger than the stapling cache's 10 KiB limit for one DER response.
MINIMUM_RESPONSE_SIZE = 10240 + 1
EXTRA_CERTIFICATE_COPIES = 20


def openssl(*arguments: str, cwd: Path) -> None:
    """Run the openssl command line tool and fail the test on error.

    :param arguments: Arguments following ``openssl``.
    :param cwd: Directory the command runs in.
    """

    result = subprocess.run(["openssl", *arguments], cwd=cwd, capture_output=True, text=True)
    assert result.returncode == 0, f"openssl {' '.join(arguments)} failed:\n{result.stdout}\n{result.stderr}"


def generate_large_ocsp_response(directory: Path) -> Path:
    """Sign a good OCSP response that carries many extra certificates.

    :param directory: Scratch directory for the request, index and response.
    """

    for name in ("ca.ocsp.pem", "server.ocsp.pem", "responder.ocsp.pem", "responder.ocsp.key"):
        shutil.copy(SSL_DIRECTORY / name, directory / name)

    serial = (
        subprocess.check_output(["openssl", "x509", "-in", "server.ocsp.pem", "-noout", "-serial"], cwd=directory, text=True)
        .strip()
        .split("=", 1)[1]
    )
    (directory / "index.txt").write_text(f"V\t300001010000Z\t\t{serial}\tunknown\t/CN=server.example.com\n")
    ca_certificate = (directory / "ca.ocsp.pem").read_text()
    (directory / "other.pem").write_text(ca_certificate * EXTRA_CERTIFICATE_COPIES)

    openssl("ocsp", "-issuer", "ca.ocsp.pem", "-cert", "server.ocsp.pem", "-no_nonce", "-reqout", "request.der", cwd=directory)
    signer = ("-CA", "ca.ocsp.pem", "-rsigner", "responder.ocsp.pem", "-rkey", "responder.ocsp.key", "-rother", "other.pem")
    exchange = ("-reqin", "request.der", "-respout", "large_ocsp_response.der")
    openssl("ocsp", "-index", "index.txt", "-ndays", "3650", *signer, *exchange, cwd=directory)

    response = directory / "large_ocsp_response.der"
    assert response.stat().st_size >= MINIMUM_RESPONSE_SIZE, response.stat().st_size
    return response


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve the request sent over the TLS session.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: server.example.com\r\n\r\n", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": ""},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer, response: Path) -> ATS:
    """Install a certificate whose prefetched OCSP response is too large to cache.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param _origin: Test-local origin configured by the test.
    :param response: Prefetched OCSP response file.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl("ssl/ca.ocsp.pem", "ssl/server.ocsp.pem", "ssl/server.ocsp.key", response)
    ats.ssl_multicert_config.add_lines(
        [
            f"dest_ip=* ssl_cert_name=server.ocsp.pem ssl_key_name=server.ocsp.key ssl_ocsp_name={response.name}",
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
    ats.allow_errors(r"stapling_cache_response: OCSP response too big")
    ats.allow_errors(r"stapling_refresh_response: can not cache response")
    return ats


def test_tls_ocsp_response_size(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tmp_path: Path) -> None:
    """A prefetched OCSP response over the size limit is refused, not cached.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param tmp_path: Scratch directory for generating the OCSP response.
    """

    if shutil.which("openssl") is None:
        pytest.skip("openssl is required")

    response = generate_large_ocsp_response(tmp_path)
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin, response=response)

    _origin.start()
    _ats.start()
    wait_for_file_lines(_ats.diags_log, r"OCSP response too big \(\d+ bytes\)", 1)

    result = curl.run(
        (
            f"--verbose --cacert '{str(_ats.ssl_directory / 'ca.ocsp.pem')}' --resolve "
            f"'server.example.com:{_ats.https_port}:127.0.0.1' "
            f"'https://server.example.com:{_ats.https_port}/'"
        ),
    )
    assert result.returncode == 0, result.output
    assert re.search(r"^< HTTP/\S+ 200", result.output, re.MULTILINE), result.output
