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
"""Each certificate of an RSA+EC line is sent compressed, with and without its OCSP staple."""

import re
import subprocess

import pytest

from tools.uranium.services import ATSFactory, wait_for_metric
from uranium_tests.tls.dual_cert import (
    SSL_DIRECTORY,
    certificate_body,
    configure_dual_lines,
    issue_certificate,
    ocsp_response,
    s_client,
    s_client_supports,
    serial_of,
)

OCSP_CA = SSL_DIRECTORY / "ca.ocsp.pem"


def test_dual_cert_compressed_certificates(ats_factory: ATSFactory) -> None:
    """ECDSA-only and RSA-only clients, each with and without asking for OCSP, get their own certificate compressed.

    Each of the four combinations runs twice. Where Traffic Server compresses through the TLS library's callbacks
    (BoringSSL), it caches compressed messages, so the first run compresses and the second is served from the cache.
    Elsewhere (OpenSSL) the library compresses on its own and Traffic Server keeps no cache or counters, and only the
    clients that do not ask for OCSP are checked.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    if not ats_factory.has_feature("TS_HAS_CERT_COMPRESSION_ZLIB"):
        pytest.skip("ATS was built without zlib certificate compression")
    # Receiving compressed certificates needs OpenSSL 3.2 or later, whose s_client lists -no_rx_cert_comp, built with zlib.
    if not s_client_supports("-no_rx_cert_comp"):
        pytest.skip("openssl s_client is older than 3.2 and cannot receive compressed certificates")
    if subprocess.run(["openssl", "zlib"], input=b"x", capture_output=True, check=False).returncode != 0:
        pytest.skip("openssl was built without zlib, so s_client cannot receive zlib-compressed certificates")

    directory = ats_factory.run_directory / "certificates"
    # Traffic Server staples only for certificates that name a responder. Nothing listens there: the prefetched responses
    # below stay fresh for the cache timeout set below, far longer than the test, so no refetch fails.
    certificates = {
        client: issue_certificate(
            directory, f"leaf-{client}", key_type, OCSP_CA, OCSP_CA.with_suffix(".key"), serial, ocsp_url="http://127.0.0.1:1"
        )
        for client, key_type, serial in (("ecdsa", "ec", 0x4EC), ("rsa", "rsa", 0x45A))
    }
    responses = {
        client: ocsp_response(certificate, OCSP_CA, directory / f"ocsp-{client}.der")
        for client, certificate in certificates.items()
    }

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(OCSP_CA, *responses.values())
    configure_dual_lines(
        ats, ("*", certificates.values()), ssl_ocsp_name=",".join(response.name for response in responses.values())
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert_chain.filename": OCSP_CA.name,
            "proxy.config.ssl.server.cert_compression.algorithms": "zlib",
            "proxy.config.ssl.server.cert_compression.cache": 1,
            "proxy.config.ssl.ocsp.enabled": 1,
            "proxy.config.ssl.ocsp.response.path": str(ats.ssl_directory),
            "proxy.config.ssl.ocsp.cache_timeout": 3600,
        }
    )
    ats.start()

    callbacks = ats_factory.has_feature("TS_HAS_CERT_COMPRESSION_CALLBACKS")
    # OpenSSL sends certificates compressed ahead of time, without the TLS 1.3 OCSP extension, so a client that asks for
    # both gets no staple there.
    for status in (False, True) if callbacks else (False,):
        for client, certificate in certificates.items():
            for attempt in ("compressed", "cached"):
                label = f"{client} client {'with' if status else 'without'} OCSP, {attempt}"
                options = "-servername server.example.com -msg" + (" -status" if status else "")
                result = s_client(ats, "tls1_3", client, options)
                assert result.returncode == 0, f"{label}: {result.output}"
                assert "CompressedCertificate" in result.output, f"{label}: the certificate was not compressed: {result.output}"
                assert certificate_body(certificate) in result.output, f"{label}: did not get {certificate.name}: {result.output}"
                stapled = re.search(rf"^\s*Serial Number: {serial_of(certificate)}$", result.output, re.MULTILINE)
                assert bool(stapled) == status, f"{label}: {'missing' if status else 'unexpected'} OCSP response: {result.output}"
                if status:
                    assert "Cert Status: good" in result.output, f"{label}: the OCSP response is not good: {result.output}"

    if not callbacks:
        return
    # Four distinct messages (two certificates, each with and without its staple), each compressed once and then reused.
    wait_for_metric(ats, "proxy.process.ssl.cert_compress.zlib", 8)
    wait_for_metric(ats, "proxy.process.ssl.cert_compress.cache_hit", 4)
    wait_for_metric(ats, "proxy.process.ssl.cert_compress.zlib_failure", 0)
