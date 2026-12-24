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
"""Traffic Server refreshes the OCSP response of each certificate of an RSA+EC line and staples the new ones."""

import re
import sys
import time
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, ServiceFactory
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, configure_dual_lines, issue_certificate, s_client, serial_of

OCSP_CA = SSL_DIRECTORY / "ca.ocsp.pem"
REFRESHED = "proxy.process.ssl.ssl_ocsp_refreshed_cert"


def metric(ats: ATS, name: str) -> int:
    """Return the current value of an ATS metric.

    :param ats: The running Traffic Server.
    :param name: Fully qualified metric name.
    """

    result = ats.traffic_ctl("metric", "get", name)
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def wait_for_metric_at_least(ats: ATS, name: str, minimum: int, timeout: float = 30) -> int:
    """Wait until an ATS metric reaches at least @a minimum, and return its value.

    :param ats: The running Traffic Server.
    :param name: Fully qualified metric name.
    :param minimum: Value the metric must reach.
    :param timeout: Maximum number of seconds to wait.
    """

    deadline = time.monotonic() + timeout
    value = metric(ats, name)
    while value < minimum and time.monotonic() < deadline:
        time.sleep(0.2)
        value = metric(ats, name)
    assert value >= minimum, f"{name} is {value}, expected at least {minimum}"
    return value


def stapled_this_update(ats: ATS, version: str, client: str, serial: str) -> str:
    """Return the "This Update" time of the OCSP response stapled for @a client, checking it covers @a serial.

    :param ats: The running Traffic Server.
    :param version: s_client protocol option, without the leading dash.
    :param client: Key in CLIENT_OPTIONS naming the key type the client accepts.
    :param serial: Serial number of the certificate the client must get, as OpenSSL prints it.
    """

    label = f"{version} {client} client"
    # Traffic Server staples a fetched response only until its cache timeout ends, and refetches it on the first pass after
    # that, so with both set to one second, a response is missing for up to a second of every refresh.
    deadline = time.monotonic() + 5
    result = s_client(ats, version, client, "-servername server.example.com -status")
    while "OCSP Response Status: successful" not in result.output and time.monotonic() < deadline:
        time.sleep(0.2)
        result = s_client(ats, version, client, "-servername server.example.com -status")
    assert result.returncode == 0, f"{label}: {result.output}"
    assert "OCSP Response Status: successful" in result.output, f"{label} received no OCSP response: {result.output}"
    assert re.search(rf"^\s*Serial Number: {serial}$", result.output, re.MULTILINE), (
        f"{label} did not receive the OCSP response for its certificate: {result.output}"
    )
    match = re.search(r"^\s*This Update: (.+)$", result.output, re.MULTILINE)
    assert match is not None, f"{label}: {result.output}"
    return match.group(1)


@pytest.mark.parametrize("version", ("tls1_2", "tls1_3"))
def test_dual_cert_ocsp_refresh(services: ServiceFactory, ats_factory: ATSFactory, version: str) -> None:
    """Both certificates' responses are fetched from the responder, refreshed, and the refreshed ones stapled.

    :param services: Factory owning the OCSP responder. Requested before ats_factory so that it is torn down after it:
        a refresh that finds the responder stopped would log errors.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param version: s_client protocol option, without the leading dash.
    """

    port = services.allocate_port()
    responder_url = f"http://127.0.0.1:{port}"
    directory = ats_factory.run_directory / "certificates"
    certificates = {
        "ecdsa": issue_certificate(directory, "leaf-ec", "ec", OCSP_CA, OCSP_CA.with_suffix(".key"), 0x1EC, ocsp_url=responder_url),
        "rsa": issue_certificate(directory, "leaf-rsa", "rsa", OCSP_CA, OCSP_CA.with_suffix(".key"), 0x15A, ocsp_url=responder_url),
    }
    serials = {client: serial_of(certificate) for client, certificate in certificates.items()}
    index = directory / "index.txt"
    index.write_text("".join(f"V\t491231235959Z\t\t{serial}\tunknown\t/CN=server.example.com\n" for serial in serials.values()))
    # Both certificates have the same subject, which an index requires to be unique unless told otherwise.
    index.with_name("index.txt.attr").write_text("unique_subject = no\n")
    responder = services.process(
        "ocsp-responder",
        [
            sys.executable,
            Path(__file__).with_name("dual_cert_ocsp_responder.py"),
            str(port),
            "--index",
            index,
            "--ca",
            OCSP_CA,
            "--rsigner",
            SSL_DIRECTORY / "responder.ocsp.pem",
            "--rkey",
            SSL_DIRECTORY / "responder.ocsp.key",
        ],
        ready_port=port,
    )

    ats = ats_factory.create("ts", enable_tls=True)
    ats.copy_to_ssl(OCSP_CA)
    configure_dual_lines(ats, ("*", certificates.values()))
    ats.records.update(
        {
            "proxy.config.ssl.server.cert_chain.filename": OCSP_CA.name,
            "proxy.config.ssl.ocsp.enabled": 1,
            # A response is stapled until the clock's second has moved on twice since it was fetched, between one and two
            # seconds, and the first pass after that refetches it.
            "proxy.config.ssl.ocsp.update_period": 1,
            "proxy.config.ssl.ocsp.cache_timeout": 1,
            # The responder answers POST only.
            "proxy.config.ssl.ocsp.request_mode": 0,
        }
    )
    # A handshake that falls between a response's expiry and its refetch gets no staple, and Traffic Server logs that.
    ats.allow_errors(r"ssl_callback_ocsp_stapling: failed to get certificate status for ")
    responder.start()
    ats.start()

    wait_for_metric_at_least(ats, REFRESHED, 2)
    first = {client: stapled_this_update(ats, version, client, serial) for client, serial in serials.items()}

    # The responder's "This Update" has a resolution of one second. Refreshes run one at a time, so of four more counted
    # from after that second, at most one started earlier, and each certificate gets at least one newer response.
    time.sleep(1.1)
    wait_for_metric_at_least(ats, REFRESHED, metric(ats, REFRESHED) + 4)
    second = {client: stapled_this_update(ats, version, client, serial) for client, serial in serials.items()}
    for client in serials:
        assert second[client] != first[client], f"{client} client got the same response after a refresh: {first[client]}"
