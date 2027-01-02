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
"""proxy.config.net.sock_option_flag_out TCP Fast Open: origin connections opened with MSG_FASTOPEN deliver their bytes."""

import hashlib
import sys
from pathlib import Path

import pytest
from tools.uranium.services import ATSFactory, Curl, ServiceFactory, offset_body, wait_for_metric


def client_tfo_enabled() -> bool:
    try:
        return int(Path("/proc/sys/net/ipv4/tcp_fastopen").read_text().split()[0]) & 1 != 0
    except (OSError, ValueError, IndexError):
        return False


pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux") or not client_tfo_enabled(),
    reason="needs Linux with the client bit of net.ipv4.tcp_fastopen",
)

# NetVCOptions::SOCK_OPT_TCP_FAST_OPEN, a bit of proxy.config.net.sock_option_flag_out.
SOCK_OPT_TCP_FAST_OPEN = 8
LENGTH = 200 * 1024 + 7  # Several TLS records and TCP segments.
FETCHES = 2


@pytest.mark.parametrize("transport", ("tls", "plain"))
def test_origin_tcp_fastopen(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, transport: str) -> None:
    """Each fetch opens a new origin connection through MSG_FASTOPEN, and the request and response arrive whole.

    The origin does not enable TFO, so with the default net.ipv4.tcp_fastopen (no 0x4 bit) the first write sends a SYN
    with a cookie request and the bytes follow the handshake: the baseline delivery path.

    :param ats_factory: Proxy factory.
    :param services: Origin factory.
    :param curl: Transport-aware client.
    :param transport: tls for an HTTPS origin (the fastopen BIO), plain for HTTP (sendmsg).
    """
    tls = transport == "tls"
    origin = services.origin("origin", ssl=tls)
    for i in range(FETCHES):
        origin.add_response(
            {"headers": f"GET /obj{i} HTTP/1.1\r\nHost: tfo.example\r\n\r\n", "body": ""},
            {"headers": f"HTTP/1.1 200 OK\r\nContent-Length: {LENGTH}\r\nConnection: close\r\n\r\n", "body": offset_body(LENGTH)},
        )
    ats = ats_factory.create("ts", enable_cache=False)
    ats.records.update(
        {
            # TFO alone; the other bits do not change delivery.
            "proxy.config.net.sock_option_flag_out": SOCK_OPT_TCP_FAST_OPEN,
            # A new origin connection, so a new MSG_FASTOPEN, for every fetch.
            "proxy.config.http.server_session_sharing.match": "none",
        }
    )
    if tls:
        ats.records.update({"proxy.config.ssl.client.verify.server.policy": "PERMISSIVE"})
    scheme, port = ("https", origin.https_port) if tls else ("http", origin.port)
    ats.remap_config.add_line(f"map / {scheme}://127.0.0.1:{port}/")
    origin.start()
    ats.start()

    expected = hashlib.sha256(offset_body(LENGTH).encode()).hexdigest()
    for i in range(FETCHES):
        result = curl.run_for(ats, f"--silent --max-time 10 -H 'Host: tfo.example' http://127.0.0.1:{ats.http_port}/obj{i}")
        assert result.returncode == 0, result.output
        assert hashlib.sha256(result.stdout.encode()).hexdigest() == expected, f"/obj{i}: {len(result.stdout)} of {LENGTH} bytes"
    # Counted once, on each connection's first write: ATS kept the TFO flag and took the MSG_FASTOPEN path.
    wait_for_metric(ats, "proxy.process.net.fastopen_out.attempts", FETCHES)
