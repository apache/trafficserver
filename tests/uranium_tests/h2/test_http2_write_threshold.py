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
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, DNSServer, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
TEST_SSL = TEST_DIRECTORY.parents[1] / "tools" / "ssl"

WRITE_BUFFER_BLOCK_SIZE = 16384


def configure_dns(services: ServiceFactory) -> DNSServer:
    """Resolve example.com to the local trickle server.

    :param services: Factory owning support services and their cleanup.
    """

    return services.dns("dns", default=["127.0.0.1"])


def configure_server(services: ServiceFactory, *, _server_port: int, _trigger: str, _threshold: int) -> ProcessService:
    """Create the TLS HTTP/2 server that trickles frames.

    :param _server_port: Test-local server port configured by the test.
    :param _trigger: The threshold that is expected to cause the flushes.
    :param _threshold: The value of that threshold, in milliseconds or bytes.
    :param services: Factory owning support services and their cleanup.
    """

    return services.process(
        "server",
        (
            sys.executable,
            TEST_DIRECTORY / "trickle_server.py",
            str(_server_port),
            TEST_SSL / "server.pem",
            TEST_SSL / "server.key",
            _trigger,
            str(_threshold),
        ),
        ready_port=_server_port,
    )


def configure_ats(
    ats_factory: ATSFactory, *, _dns: DNSServer, _server_port: int, _size_threshold: int, _time_threshold: int
) -> ATS:
    """Configure outbound H2 and the selected write thresholds.

    :param _dns: Test-local dns configured by the test.
    :param _server_port: Test-local server port configured by the test.
    :param _size_threshold: Pending bytes that trigger a flush.
    :param _time_threshold: Milliseconds after which pending bytes are flushed.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    ats.add_default_ssl_files()
    ats.ssl_multicert_config.add_lines(
        (
            "ssl_multicert:",
            '  - dest_ip: "*"',
            "    ssl_cert_name: server.pem",
            "    ssl_key_name: server.key",
        )
    )
    ats.remap_config.add_line(f"map / https://example.com:{_server_port}/")
    ats.records.update(
        {
            "proxy.config.ssl.client.alpn_protocols": "h2,http/1.1",
            "proxy.config.http.server_session_sharing.pool": "thread",
            "proxy.config.ssl.client.verify.server.policy": "PERMISSIVE",
            "proxy.config.dns.nameservers": f"127.0.0.1:{_dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.http2.write_buffer_block_size": WRITE_BUFFER_BLOCK_SIZE,
            "proxy.config.http2.write_size_threshold": _size_threshold / WRITE_BUFFER_BLOCK_SIZE,
            "proxy.config.http2.write_time_threshold": _time_threshold,
            "proxy.config.diags.debug.enabled": 0,
            "proxy.config.diags.debug.tags": "http",
        }
    )
    return ats


def configure_client(services: ServiceFactory, *, _ats: ATS, _trigger: str, _threshold: int) -> ProcessService:
    """Create the HTTP/2 client that measures frame delivery timing.

    :param _ats: Test-local ats configured by the test.
    :param _trigger: The threshold that is expected to cause the flushes.
    :param _threshold: The value of that threshold, in milliseconds or bytes.
    :param services: Factory owning support services and their cleanup.
    """

    return services.process(
        "client",
        (
            sys.executable,
            TEST_DIRECTORY / "trickle_client.py",
            "example.com",
            str(_ats.https_port),
            TEST_SSL / "server.pem",
            _trigger,
            str(_threshold),
        ),
    )


@pytest.mark.parametrize("trigger", ("time", "size"))
def test_http2_write_threshold(ats_factory: ATSFactory, services: ServiceFactory, trigger: str) -> None:
    """ATS flushes small DATA frames to both peers by time or by size.

    Each case puts the other threshold out of reach. The expected flushes then
    show that the threshold under test works, and its absence leaves no flush
    before the end of the stream.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param trigger: The threshold under test.
    """
    if trigger == "time":
        # Larger than the 100 ms default, so that ignoring the configured value flushes too early.
        time_threshold = threshold = 200
        # Larger than the framed body.
        size_threshold = WRITE_BUFFER_BLOCK_SIZE
    else:
        size_threshold = threshold = 512
        # Longer than the test.
        time_threshold = 120_000

    _server_port = services.allocate_port()
    _dns = configure_dns(services)
    _server = configure_server(services, _server_port=_server_port, _trigger=trigger, _threshold=threshold)
    _ats = configure_ats(
        ats_factory, _dns=_dns, _server_port=_server_port, _size_threshold=size_threshold, _time_threshold=time_threshold
    )
    _client = configure_client(services, _ats=_ats, _trigger=trigger, _threshold=threshold)

    _dns.start()
    _server.start()
    _ats.start()
    # run() and wait() raise if the peer exits with an error.
    _client.run(timeout=60)
    _server.wait(timeout=10)
