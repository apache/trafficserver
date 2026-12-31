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

import hashlib
import hmac
import re
import time
from pathlib import Path

import pytest
from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent

ACCESS_KEY = "AKIAIOSFODNN7EXAMPLE"
SECRET_KEY = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"
HOST = "www.example.com"
REGION = "us-east-1"
EMPTY_SHA256 = hashlib.sha256(b"").hexdigest()

CASES = (
    # (request_path, service, expected_payload_hash, expected_canonical_uri)
    ("/s3-default/my%20file", "s3", "UNSIGNED-PAYLOAD", "/s3-default/my%20file"),
    ("/mpv2-config/my%20file", "mediapackagev2", EMPTY_SHA256, "/mpv2-config/my%2520file"),
    ("/mpv2-override/my%20file", "mediapackagev2", "UNSIGNED-PAYLOAD", "/mpv2-override/my%20file"),
    ("/s3-override/my%20file", "s3", EMPTY_SHA256, "/s3-override/my%2520file"),
)


def compute_sigv4_auth(canonical_uri: str, service: str, payload_hash: str, amz_date: str) -> str:
    """Compute the expected AWS SigV4 Authorization header value.

    :param canonical_uri: Canonical URI path the signature covers, URI-encoded as the service under test expects.
    :param service: AWS service name in the credential scope.
    :param payload_hash: Value of the x-amz-content-sha256 header the plugin sent.
    :param amz_date: Value of the x-amz-date header, in ISO 8601 basic format.
    :return: The Authorization header value.
    """

    date = amz_date[:8]
    signed_headers = "host;x-amz-content-sha256;x-amz-date"
    canonical_headers = f"host:{HOST}\nx-amz-content-sha256:{payload_hash}\nx-amz-date:{amz_date}\n"
    canonical_req = f"GET\n{canonical_uri}\n\n{canonical_headers}\n{signed_headers}\n{payload_hash}"
    cr_hash = hashlib.sha256(canonical_req.encode("utf-8")).hexdigest()
    scope = f"{date}/{REGION}/{service}/aws4_request"
    string_to_sign = f"AWS4-HMAC-SHA256\n{amz_date}\n{scope}\n{cr_hash}"

    def sign(key: bytes, msg: str) -> bytes:
        """Return the HMAC-SHA256 of a message, one step of the SigV4 signing key derivation.

        :param key: HMAC key.
        :param msg: Message to authenticate.
        :return: The raw digest.
        """

        return hmac.new(key, msg.encode("utf-8"), hashlib.sha256).digest()

    k_date = sign(("AWS4" + SECRET_KEY).encode("utf-8"), date)
    k_region = sign(k_date, REGION)
    k_service = sign(k_region, service)
    k_signing = sign(k_service, "aws4_request")
    signature = hmac.new(k_signing, string_to_sign.encode("utf-8"), hashlib.sha256).hexdigest()
    return f"AWS4-HMAC-SHA256 Credential={ACCESS_KEY}/{scope},SignedHeaders={signed_headers},Signature={signature}"


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Register one 200 OK response for each test path.

    :param services: Factory owning support services and their cleanup.
    :return: The configured origin.
    """

    origin = services.origin("server")
    for path, *_ in CASES:
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\n\r\n"},
            {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\n", "body": "ok"},
        )
    return origin


def configure_ats(ats_factory: ATSFactory, *, origin: OriginServer) -> ATS:
    """Configure remap rules exercising v4-service, v4-sign-payload, and v4-double-encode.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Origin that the remap rules forward to.
    :return: The configured Traffic Server instance.
    """

    ats = ats_factory.create("ts")
    if not ats.plugin_exists("origin_server_auth.so"):
        pytest.skip("origin_server_auth.so is required")

    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.show_location": 0,
            "proxy.config.diags.debug.tags": "origin_server_auth",
            "proxy.config.url_remap.pristine_host_hdr": 1,
        }
    )

    rules = TEST_DIRECTORY / "rules" / "v4-service-test.test_input"
    ats.copy_to_config(rules)
    rules_path = ats.config_directory / rules.name

    common = (
        f"@plugin=origin_server_auth.so @pparam=--access_key={ACCESS_KEY} "
        f"@pparam=--secret_key={SECRET_KEY} @pparam=--version=awsv4 @pparam=--v4-include-headers=host"
    )
    ats.remap_config.add_lines(
        (
            f"map http://{HOST}/s3-default http://127.0.0.1:{origin.port}/s3-default {common}",
            (
                f"map http://{HOST}/mpv2-config http://127.0.0.1:{origin.port}/mpv2-config "
                f"@plugin=origin_server_auth.so @pparam=--config @pparam={rules_path}"
            ),
            (
                f"map http://{HOST}/mpv2-override http://127.0.0.1:{origin.port}/mpv2-override {common} "
                f"@pparam=--v4-service=mediapackagev2 @pparam=--v4-sign-payload=false @pparam=--v4-double-encode=false"
            ),
            (
                f"map http://{HOST}/s3-override http://127.0.0.1:{origin.port}/s3-override {common} "
                f"@pparam=--v4-sign-payload=true @pparam=--v4-double-encode=true"
            ),
        )
    )
    return ats


def read_signed_headers(log_path: Path, offset: int) -> tuple[str, str, str, int]:
    """Wait for origin_server_auth debug output and extract the signed headers.

    :param log_path: Traffic Server output file that holds the plugin's debug lines.
    :param offset: Character position in the file where this request's output starts.
    :return: The payload hash, date and Authorization values, then the file length to use as the next offset.
    """

    deadline = time.monotonic() + 5.0
    while True:
        content = log_path.read_text(errors="replace")
        chunk = content[offset:]
        sha = re.search(r"Set the header x-amz-content-sha256: (\S+)", chunk)
        date = re.search(r"Set the header x-amz-date: (\S+)", chunk)
        auth = re.search(r"Set the header Authorization: (.+)", chunk)
        if sha and date and auth:
            return sha.group(1), date.group(1), auth.group(1).strip(), len(content)
        if time.monotonic() >= deadline:
            raise AssertionError(f"Timed out waiting for signed headers in log chunk:\n{chunk}")
        time.sleep(0.05)


def test_v4_service(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Verify v4-service, v4-sign-payload, and v4-double-encode defaults and overrides.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin=origin)
    origin.start()
    ats.start()

    log_offset = 0
    for path, service, expected_payload_hash, expected_canonical_uri in CASES:
        result = curl.get(ats, path, headers={"Host": HOST}, options="--silent --verbose")
        assert result.returncode == 0, result.output
        assert "200 OK" in result.stderr

        actual_sha, amz_date, actual_auth, log_offset = read_signed_headers(ats.traffic_out, log_offset)
        assert actual_sha == expected_payload_hash, f"{path}: unexpected x-amz-content-sha256"
        expected_auth = compute_sigv4_auth(expected_canonical_uri, service, expected_payload_hash, amz_date)
        assert actual_auth == expected_auth, f"{path}: Authorization header mismatch"
