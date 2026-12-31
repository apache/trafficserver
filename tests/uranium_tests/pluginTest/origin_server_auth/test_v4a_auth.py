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
HOST = "mfzwi23gnjvgw.mrap.accesspoint.s3-global.amazonaws.com"

# NIST P-256 curve parameters for independent ECDSA signature verification.
P256_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
P256_A = P256_P - 3
P256_N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
P256_G = (
    0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
    0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5,
)


def ec_add(p1: tuple[int, int] | None, p2: tuple[int, int] | None) -> tuple[int, int] | None:
    """Add two NIST P-256 points, so the test verifies signatures without a crypto library.

    :param p1: First point as (x, y), or None for the point at infinity.
    :param p2: Second point as (x, y), or None for the point at infinity.
    :return: The sum as (x, y), or None for the point at infinity.
    """

    if p1 is None:
        return p2
    if p2 is None:
        return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2:
        if (y1 + y2) % P256_P == 0:
            return None
        lam = (3 * x1 * x1 + P256_A) * pow(2 * y1, -1, P256_P) % P256_P
    else:
        lam = (y2 - y1) * pow(x2 - x1, -1, P256_P) % P256_P
    x3 = (lam * lam - x1 - x2) % P256_P
    y3 = (lam * (x1 - x3) - y1) % P256_P
    return (x3, y3)


def ec_mul(k: int, pt: tuple[int, int]) -> tuple[int, int] | None:
    """Multiply a NIST P-256 point by a scalar with double-and-add.

    :param k: Scalar multiplier.
    :param pt: Point to multiply, as (x, y).
    :return: The product as (x, y), or None for the point at infinity.
    """

    res: tuple[int, int] | None = None
    addend: tuple[int, int] | None = pt
    while k > 0:
        if k & 1:
            res = ec_add(res, addend)
        addend = ec_add(addend, addend)
        k >>= 1
    return res


def derive_sigv4a_public_key(access_key: str, secret_key: str) -> tuple[int, int]:
    """Derive the SigV4A NIST P-256 public key point from AWS credentials.

    :param access_key: AWS access key ID, which the key derivation mixes into its input.
    :param secret_key: AWS secret access key, which the key derivation uses as its HMAC key.
    :return: The public key point as (x, y).
    """

    key = ("AWS4A" + secret_key).encode("utf-8")
    for counter in range(1, 255):
        fixed = b"\x00\x00\x00\x01AWS4-ECDSA-P256-SHA256\x00" + access_key.encode("utf-8") + bytes([counter]) + b"\x00\x00\x01\x00"
        k0 = int.from_bytes(hmac.new(key, fixed, hashlib.sha256).digest(), "big")
        if k0 <= P256_N - 2:
            pub = ec_mul(k0 + 1, P256_G)
            assert pub is not None
            return pub
    raise AssertionError("SigV4A KDF failed to derive a key")


def verify_der_ecdsa_sha256(pub: tuple[int, int], msg: bytes, der_hex: str) -> bool:
    """Verify an ASN.1 DER ECDSA-P256-SHA256 signature.

    :param pub: Public key point as (x, y).
    :param msg: Signed message, which the function hashes with SHA-256.
    :param der_hex: Signature as lowercase hex of its DER encoding.
    :return: True if the signature is valid for the message under the public key.
    """

    der = bytes.fromhex(der_hex)
    if len(der) < 8 or der[0] != 0x30 or der[1] != len(der) - 2 or der[2] != 0x02:
        return False
    r_len = der[3]
    r = int.from_bytes(der[4 : 4 + r_len], "big")
    s_idx = 4 + r_len
    if s_idx + 2 > len(der) or der[s_idx] != 0x02:
        return False
    s_len = der[s_idx + 1]
    if s_idx + 2 + s_len != len(der):
        return False
    s = int.from_bytes(der[s_idx + 2 : s_idx + 2 + s_len], "big")
    if not (1 <= r < P256_N and 1 <= s < P256_N):
        return False

    z = int.from_bytes(hashlib.sha256(msg).digest(), "big")
    w = pow(s, -1, P256_N)
    pt = ec_add(ec_mul((z * w) % P256_N, P256_G), ec_mul((r * w) % P256_N, pub))
    return pt is not None and (pt[0] % P256_N) == r


def build_string_to_sign(path: str, region_set: str, amz_date: str) -> bytes:
    """Build the SigV4A string to sign for the plugin's signed GET request.

    :param path: Request path as the origin receives it.
    :param region_set: Value of the x-amz-region-set header the plugin signed.
    :param amz_date: Value of the x-amz-date header, in ISO 8601 basic format.
    :return: The string to sign, UTF-8 encoded.
    """

    signed_headers = "host;x-amz-content-sha256;x-amz-date;x-amz-region-set"
    canonical_headers = (
        f"host:{HOST}\nx-amz-content-sha256:UNSIGNED-PAYLOAD\nx-amz-date:{amz_date}\nx-amz-region-set:{region_set}\n"
    )
    canonical_req = f"GET\n{path}\n\n{canonical_headers}\n{signed_headers}\nUNSIGNED-PAYLOAD"
    cr_hash = hashlib.sha256(canonical_req.encode("utf-8")).hexdigest()
    scope = f"{amz_date[:8]}/s3/aws4_request"
    return f"AWS4-ECDSA-P256-SHA256\n{amz_date}\n{scope}\n{cr_hash}".encode()


def read_signed_headers(log_path: Path, offset: int) -> tuple[str, str, str, str, int]:
    """Wait for origin_server_auth debug output and extract the SigV4A headers.

    :param log_path: Traffic Server output file that holds the plugin's debug lines.
    :param offset: Character position in the file where this request's output starts.
    :return: The payload hash, date, region set and Authorization values, then the file length to use as the next offset.
    """

    deadline = time.monotonic() + 5.0
    while True:
        content = log_path.read_text(errors="replace")
        chunk = content[offset:]
        sha = re.search(r"Set the header x-amz-content-sha256: (\S+)", chunk)
        date = re.search(r"Set the header x-amz-date: (\S+)", chunk)
        rset = re.search(r"Set the header x-amz-region-set: (\S+)", chunk)
        auth = re.search(r"Set the header Authorization: (.+)", chunk)
        if sha and date and rset and auth:
            return sha.group(1), date.group(1), rset.group(1), auth.group(1).strip(), len(content)
        if time.monotonic() >= deadline:
            raise AssertionError(f"Timed out waiting for SigV4A headers in log chunk:\n{chunk}")
        time.sleep(0.05)


def test_v4a_auth(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Verify awsv4a signing with default '*' and custom config-file v4a-region-set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    cases = (
        ("/mrap-default/obj", "*"),
        ("/mrap-custom/obj", "us-east-1,us-west-2"),
    )

    origin: OriginServer = services.origin("server")
    for path, _ in cases:
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\n\r\n"},
            {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\n", "body": "ok"},
        )

    ats: ATS = ats_factory.create("ts")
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

    rules = TEST_DIRECTORY / "rules" / "v4a-test.test_input"
    ats.copy_to_config(rules)
    rules_path = ats.config_directory / rules.name

    ats.remap_config.add_lines(
        (
            (
                f"map http://{HOST}/mrap-default http://127.0.0.1:{origin.port}/mrap-default "
                f"@plugin=origin_server_auth.so @pparam=--access_key={ACCESS_KEY} @pparam=--secret_key={SECRET_KEY} "
                f"@pparam=--version=awsv4a @pparam=--v4-include-headers=host"
            ),
            (
                f"map http://{HOST}/mrap-custom http://127.0.0.1:{origin.port}/mrap-custom "
                f"@plugin=origin_server_auth.so @pparam=--config @pparam={rules_path}"
            ),
        )
    )

    origin.start()
    ats.start()

    pub = derive_sigv4a_public_key(ACCESS_KEY, SECRET_KEY)
    log_offset = 0
    for path, expected_region_set in cases:
        result = curl.get(
            ats,
            path,
            headers={"Host": HOST, "X-Amz-Region-Set": "forged"},
            options="--silent --verbose",
        )
        assert result.returncode == 0, result.output
        assert "200 OK" in result.stderr

        sha, amz_date, region_set, auth, log_offset = read_signed_headers(ats.traffic_out, log_offset)
        assert sha == "UNSIGNED-PAYLOAD"
        assert region_set == expected_region_set

        prefix = (
            f"AWS4-ECDSA-P256-SHA256 Credential={ACCESS_KEY}/{amz_date[:8]}/s3/aws4_request, "
            "SignedHeaders=host;x-amz-content-sha256;x-amz-date;x-amz-region-set, Signature="
        )
        assert auth.startswith(prefix), f"Unexpected Authorization header: {auth}"
        sig_hex = auth[len(prefix) :]
        sts = build_string_to_sign(path, expected_region_set, amz_date)
        assert verify_der_ecdsa_sha256(pub, sts, sig_hex), f"Invalid ECDSA signature for {path}"


def test_v4a_empty_region_set_fails(ats_factory: ATSFactory) -> None:
    """An empty v4a-region-set stops the remap rule from loading.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    if not ats.plugin_exists("origin_server_auth.so"):
        pytest.skip("origin_server_auth.so is required")

    ats.records.update({"proxy.config.diags.debug.enabled": 1, "proxy.config.diags.debug.tags": "origin_server_auth"})
    ats.remap_config.add_line(
        f"map http://{HOST}/ http://127.0.0.1:1/ @plugin=origin_server_auth.so "
        f"@pparam=--access_key={ACCESS_KEY} @pparam=--secret_key={SECRET_KEY} "
        f"@pparam=--version=awsv4a @pparam=--v4a-region-set="
    )
    ats.expect_start_failure(r"empty v4a-region-set")
    ats.start()
    assert not ats.is_running
