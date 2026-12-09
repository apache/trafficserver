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
"""Verify the origin TLS version, cipher and group log fields and metrics."""

import re

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory, wait_for_file_lines

TLS12_CIPHER = "ECDHE-RSA-AES128-GCM-SHA256"

# TLS libraries spell the same group differently: BoringSSL and the ATS
# metric table use the NIST name, OpenSSL's TLS group API the SECG one.
P256_NAMES = ("P-256", "secp256r1", "prime256v1")
P384_NAMES = ("P-384", "secp384r1")

LOG_LINE = re.compile(r"^(\S+) pqssl=(\d) pqssv=(\S+) pqssc=(\S+) pqssg=(\S+) sstc=(\d+)$", re.MULTILINE)


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the clear-text origin behind every TLS endpoint and the /plain path.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("server")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: www.example.com\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\n", "body": "curl test"},
    )
    return origin


def configure_tls_origin(ats_factory: ATSFactory, name: str, origin: OriginServer, records: dict[str, str | int]) -> ATS:
    """Create an ATS TLS endpoint that the proxy treats as its origin.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique service name within this test.
    :param origin: Clear-text origin behind the TLS endpoint.
    :param records: TLS policy pinning what the endpoint negotiates.
    """

    ats = ats_factory.create(name, enable_tls=True)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.http.cache.http": 0,
            "proxy.config.exec_thread.autoconfig.scale": 1.0,
            **records,
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.http_port}")
    return ats


def configure_proxy(ats_factory: ATSFactory, *, origin: OriginServer, ts_12: ATS, ts_13: ATS) -> ATS:
    """Create the ATS instance whose origin TLS attributes are logged and counted.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Clear-text origin behind the /plain path.
    :param ts_12: TLS 1.2 endpoint behind the /tls12 path.
    :param ts_13: TLS 1.3 endpoint behind the /tls13 path.
    """

    ats = ats_factory.create("proxy", enable_tls=True)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.http.cache.http": 0,
            "proxy.config.exec_thread.autoconfig.scale": 1.0,
            # A global pool lets the repeated /tls13 request reuse the first one's
            # origin connection whichever thread serves it.
            "proxy.config.http.server_session_sharing.pool": "global",
            "proxy.config.ssl.client.verify.server.policy": "PERMISSIVE",
        }
    )
    ats.remap_config.add_lines(
        (
            f"map /tls12 https://127.0.0.1:{ts_12.https_port}/",
            f"map /tls13 https://127.0.0.1:{ts_13.https_port}/",
            f"map /plain http://127.0.0.1:{origin.http_port}/",
        )
    )
    ats.set_logging_yaml(
        {
            "logging": {
                "formats": [
                    {
                        "name": "origin_tls",
                        "format": "%<cquup> pqssl=%<pqssl> pqssv=%<pqssv> pqssc=%<pqssc> pqssg=%<pqssg> sstc=%<sstc>",
                    }
                ],
                "logs": [{"filename": "origin_tls", "format": "origin_tls"}],
            }
        }
    )
    return ats


def request(ats: ATS, path: str, *, _curl: Curl) -> None:
    """Send one plain-text request through the proxy.

    The client side stays plain text so the request works over both TCP and
    Unix socket client transports; the remaps still use TLS to the origins.

    :param ats: Proxy under test.
    :param path: Request path selecting the origin.
    :param _curl: Test-local curl configured by the test.
    """

    result = _curl.run_for(ats, f"'http://127.0.0.1:{ats.http_port}{path}'")
    assert result.returncode == 0, result.output
    assert "curl test" in result.stdout


def metrics(ats: ATS, prefix: str) -> dict[str, int]:
    """Read every integer metric whose name starts with @a prefix.

    :param ats: Traffic Server instance to query.
    :param prefix: Metric name prefix.
    """

    result = ats.traffic_ctl("metric", "match", re.escape(prefix))
    assert result.returncode == 0, result.output
    values: dict[str, int] = {}
    for line in result.stdout.splitlines():
        name, _, value = line.partition(" ")
        if name.startswith(prefix):
            values[name] = int(value)
    return values


def supports_negotiated_group(ats: ATS) -> bool:
    """Return whether the TLS library ATS is linked against reports negotiated groups.

    ATS registers the per-group counters only when it can name the negotiated
    group, so their presence is the capability signal.

    :param ats: Running Traffic Server instance to query.
    """

    return bool(metrics(ats, "proxy.process.ssl.group.user_agent."))


def group_count(group_metrics: dict[str, int], names: tuple[str, ...]) -> int:
    """Return the origin handshakes counted for a group under any of its names.

    :param group_metrics: Origin group counters by metric name.
    :param names: The spellings the TLS library may use for the group.
    """

    return sum(group_metrics.get(f"proxy.process.ssl.group.origin_server.{name}", 0) for name in names)


def test_tls_origin_tls_log(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """pqssv, pqssc and pqssg describe the origin connection, new or reused.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    _origin = configure_origin(services)
    _ts_12 = configure_tls_origin(
        ats_factory,
        "ts_12",
        _origin,
        {
            "proxy.config.ssl.TLSv1_3.enabled": 0,
            "proxy.config.ssl.server.cipher_suite": TLS12_CIPHER,
            "proxy.config.ssl.server.groups_list": "P-256",
        },
    )
    _ts_13 = configure_tls_origin(
        ats_factory,
        "ts_13",
        _origin,
        {
            "proxy.config.ssl.TLSv1_2": 0,
            "proxy.config.ssl.server.groups_list": "P-384",
        },
    )
    _proxy = configure_proxy(ats_factory, origin=_origin, ts_12=_ts_12, ts_13=_ts_13)

    _origin.start()
    for ats in (_ts_12, _ts_13, _proxy):
        ats.start()

    for path in ("/tls12", "/tls13", "/tls13", "/plain"):
        request(_proxy, path, _curl=curl)

    log = wait_for_file_lines(_proxy.log_directory / "origin_tls.log", LOG_LINE.pattern, 4)
    entries = LOG_LINE.findall(log)
    assert [entry[0] for entry in entries] == ["/tls12", "/tls13", "/tls13", "/plain"], log
    tls12, tls13_new, tls13_reused, plain = entries

    assert tls12[1:4] == ("1", "TLSv1.2", TLS12_CIPHER), log
    # BoringSSL does not allow configuring TLS 1.3 suites, so the TLS 1.3
    # suite is checked by form rather than pinned.
    assert tls13_new[1:3] == ("1", "TLSv1.3"), log
    assert tls13_new[3].startswith("TLS_"), log
    assert tls13_new[5] == "0", log
    # The reused origin connection reports the attributes its handshake negotiated.
    assert tls13_reused[5] == "1", log
    assert tls13_reused[1:5] == tls13_new[1:5], log
    assert plain[1:5] == ("0", "-", "-", "-"), log

    # Only the two new origin connections did a handshake.
    totals = metrics(_proxy, "proxy.process.ssl.origin_server_total_")
    assert totals["proxy.process.ssl.origin_server_total_tlsv12"] == 1, totals
    assert totals["proxy.process.ssl.origin_server_total_tlsv13"] == 1, totals

    ciphers = metrics(_proxy, "proxy.process.ssl.cipher.origin_server.")
    assert ciphers[f"proxy.process.ssl.cipher.origin_server.{TLS12_CIPHER}"] == 1, ciphers
    assert ciphers[f"proxy.process.ssl.cipher.origin_server.{tls13_new[3]}"] == 1, ciphers
    assert sum(ciphers.values()) == 2, ciphers

    groups = metrics(_proxy, "proxy.process.ssl.group.origin_server.")
    if supports_negotiated_group(_proxy):
        assert tls12[4] in P256_NAMES, log
        assert tls13_new[4] in P384_NAMES, log
        assert group_count(groups, P256_NAMES) == 1, groups
        assert group_count(groups, P384_NAMES) == 1, groups
        assert sum(groups.values()) == 2, groups
    else:
        assert (tls12[4], tls13_new[4]) == ("-", "-"), log
        assert not groups, groups
