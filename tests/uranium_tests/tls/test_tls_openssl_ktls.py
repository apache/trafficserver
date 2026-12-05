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
"""proxy.config.ssl.ktls.enabled with OpenSSL: the library moves TLS 1.3 transmit to the kernel at start-up.

The test skips without Linux, OpenSSL 3 built with kTLS, the TLS ULP or /proc/net/tls_stat. Set
ATS_URTEST_EXPECT_OPENSSL_KTLS=1 where all of them must be present, to make each of those skips a failure.
"""

import hashlib
import os
import re
import shutil
import socket
import subprocess
import sys
from pathlib import Path

import pytest
from tools.uranium.services import ATSFactory, Curl, ProceduralContext, ServiceFactory, offset_body

TLS_STAT = Path("/proc/net/tls_stat")
TCP_ULP = 31  # include/uapi/linux/tcp.h
LENGTH = 1024 * 1024 + 123
EXPECT = "ATS_URTEST_EXPECT_OPENSSL_KTLS"


def require(condition: bool, reason: str) -> None:
    """Skip unless @a condition holds, or fail where EXPECT is 1."""
    if condition:
        return
    if os.environ.get(EXPECT) == "1":
        pytest.fail(f"{reason}, but {EXPECT}=1")
    pytest.skip(reason)


def kernel_has_ulp() -> bool:
    """Whether a TCP socket here can take the TLS ULP; the setsockopt loads tls.ko on demand, as OpenSSL's does."""
    with socket.create_server(("127.0.0.1", 0)) as listener, socket.create_connection(listener.getsockname()) as client:
        try:
            client.setsockopt(socket.IPPROTO_TCP, TCP_ULP, b"tls")
        except OSError:
            return False
    return True


def tx_sw() -> int:
    """TlsTxSw: connections whose transmit the kernel switched to software kTLS, in this network namespace."""
    for line in TLS_STAT.read_text().splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[0] == "TlsTxSw":
            return int(fields[1])
    raise AssertionError(f"no TlsTxSw in {TLS_STAT}")


def openssl_release(version: str) -> tuple[int, int] | None:
    """Major and minor version from an "OpenSSL x.y.z ..." version string."""
    match = re.match(r"OpenSSL (\d+)\.(\d+)\.", version)
    return (int(match.group(1)), int(match.group(2))) if match else None


def linked_libssl(binary: Path) -> Path | None:
    """The libssl file the dynamic loader resolves for @a binary, or None when it links none dynamically."""
    if shutil.which("ldd") is None:
        return None
    result = subprocess.run(("ldd", str(binary)), capture_output=True, text=True, check=False)
    found = re.search(r"^\s*libssl\.so\S*\s+=>\s+(/\S+)", result.stdout, re.MULTILINE)
    return Path(found.group(1)).resolve() if found else None


def libssl_has_ktls(traffic_server: Path) -> bool:
    """Whether the openssl CLI loads traffic_server's libssl and was built with kTLS (its s_server offers -ktls)."""
    cli = shutil.which("openssl")
    if cli is None or (library := linked_libssl(traffic_server)) is None or linked_libssl(Path(cli)) != library:
        return False
    usage = subprocess.run((cli, "s_server", "-help"), capture_output=True, text=True, check=False)
    return "-ktls" in usage.stdout + usage.stderr


def test_tls_openssl_ktls(
    procedural_context: ProceduralContext, ats_factory: ATSFactory, services: ServiceFactory, curl: Curl
) -> None:
    """The same TLS 1.3 fetch leaves TlsTxSw unchanged with kTLS off and raises it by exactly one with kTLS on.

    :param procedural_context: Runtime that locates traffic_server.
    :param ats_factory: Proxy factory.
    :param services: Origin factory.
    :param curl: Transport-aware client.
    """
    require(sys.platform.startswith("linux"), "needs Linux kTLS")
    library = ats_factory.tls_library()
    # BoringSSL and AWS-LC report "OpenSSL 1.1.1 (compatible; ...)" and have no SSL_OP_ENABLE_KTLS.
    release = openssl_release(library)
    require(release is not None and release >= (3, 0), f"needs OpenSSL 3 or later kTLS, ATS links {library!r}")
    require(
        libssl_has_ktls(procedural_context.runtime.ats_bin / "traffic_server"),
        f"cannot confirm that traffic_server's {library!r} libssl was built with kTLS",
    )
    require(kernel_has_ulp(), "the kernel offers no TLS ULP (CONFIG_TLS)")
    # Kernels whose tls module predates its MIB counters have no tls_stat.
    require(TLS_STAT.exists(), f"the kernel has no {TLS_STAT}")

    origin = services.origin("origin")
    for enabled in (0, 1):
        origin.add_response(
            {"headers": f"GET /ktls{enabled} HTTP/1.1\r\nHost: ktls.example\r\n\r\n", "body": ""},
            {"headers": f"HTTP/1.1 200 OK\r\nContent-Length: {LENGTH}\r\n\r\n", "body": offset_body(LENGTH)},
        )
    origin.start()

    expected = hashlib.sha256(offset_body(LENGTH).encode()).hexdigest()
    rises: dict[int, int] = {}
    for enabled in (0, 1):
        ats = ats_factory.create(f"ts-ktls{enabled}", enable_tls=True, enable_cache=False)
        ats.add_default_ssl_files()
        # A system openssl.cnf can turn kTLS on for every SSL_CTX; neither ATS nor curl reads one here.
        ats.set_environment("OPENSSL_CONF", os.devnull)
        ats.records.update({"proxy.config.ssl.ktls.enabled": enabled})
        ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
        ats.start()

        before = tx_sw()
        result = curl.run_script(
            ats,
            f"OPENSSL_CONF={os.devnull} {{curl_base}} --insecure --silent --max-time 10 --http1.1 --tlsv1.3 "
            f"--tls13-ciphers TLS_AES_128_GCM_SHA256 -H 'Host: ktls.example' https://127.0.0.1:{ats.https_port}/ktls{enabled}",
        )
        assert result.returncode == 0, result.output
        digest = hashlib.sha256(result.stdout.encode()).hexdigest()
        assert digest == expected, f"/ktls{enabled}: {len(result.stdout)} of {LENGTH} bytes"
        rises[enabled] = tx_sw() - before
        ats.stop()

    assert rises[0] == 0, f"TlsTxSw rose by {rises[0]} with kTLS off: curl, ATS or another socket in this namespace switched"
    assert rises[1] == 1, f"TlsTxSw rose by {rises[1]} with kTLS on: OpenSSL did not switch exactly ATS's one connection"
