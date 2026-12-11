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

import sys
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, CommandResult, Curl, OriginServer, ServiceFactory, wait_for_file_lines

pytestmark = pytest.mark.skipif(
    not sys.platform.startswith("linux"),
    reason="needs Linux: 127.0.0.2 as a second loopback address for a client outside the localhost rule",
)

DEFAULT_IP_ALLOW = Path(__file__).parents[3] / "configs" / "ip_allow.yaml.default"

# The shipped default denies CONNECT to loopback destinations. This test's origin is on
# loopback, so let the proxy reach it; the inbound rules under test are unchanged.
ALLOW_LOOPBACK_ORIGIN = "  - apply: out\n    ip_addrs: 127.0.0.1\n    action: allow\n    methods: ALL\n"

# The documented way to accept CONNECT from a client network: deny the same methods as the
# default rule, without CONNECT, ahead of the 0/0 rule.
ALLOW_CLIENT_CONNECT = "  - apply: in\n    ip_addrs: 127.0.0.2\n    action: deny\n    methods: [PURGE, PUSH, DELETE, TRACE]\n"

OUTSIDE_CLIENT = "127.0.0.2"


def without_connect_deny(text: str) -> str:
    """Remove CONNECT from the default 0/0 and ::/0 inbound deny lists.

    :param text: Complete ip_allow.yaml contents built from the shipped default.
    """

    inbound_deny = "      - TRACE\n      - CONNECT\n"
    assert text.count(inbound_deny) == 2, "unexpected inbound deny lists in the default ip_allow.yaml"
    return text.replace(inbound_deny, "      - TRACE\n")


def default_ip_allow(*extra_rules: str) -> str:
    """Return the shipped default ip_allow.yaml with rules placed ahead of its own.

    :param extra_rules: YAML rule items inserted right after the top level key.
    """

    text = DEFAULT_IP_ALLOW.read_text()
    assert text.count("\nip_allow:\n") == 1, "unexpected layout in the default ip_allow.yaml"
    return text.replace("\nip_allow:\n", "\nip_allow:\n" + "".join(extra_rules), 1)


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the origin: TLS for tunnels, plain HTTP for proxied requests.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin", both=True)
    origin.add_response(
        {"headers": f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{origin.https_port}\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, name: str, ip_allow: str, *, _origin: OriginServer) -> ATS:
    """Configure a forward proxy that also routes one SNI name to the origin.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique service name within this test.
    :param ip_allow: Complete ip_allow.yaml contents.
    :param _origin: Test-local origin configured by the test.
    """

    ats = ats_factory.create(f"ts-{name}", enable_cache=False, enable_tls=True)
    ats.add_default_ssl_files()
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|ip_allow|ssl|sni",
            "proxy.config.http.connect_ports": str(_origin.https_port),
            "proxy.config.url_remap.remap_required": 0,
        }
    )
    ats.ip_allow_config.add_lines(ip_allow)
    ats.write_config_file(
        "sni.yaml",
        f"sni:\n  - fqdn: tunnel.example.com\n    tunnel_route: 127.0.0.1:{_origin.https_port}\n",
    )
    return ats


def connect(ats: ATS, client: str, *, _curl: Curl, _origin: OriginServer) -> CommandResult:
    """Send one CONNECT through the proxy from the given client address.

    :param ats: Traffic Server instance acting as the forward proxy.
    :param client: Local source address curl binds to.
    :param _curl: Test-local curl configured by the test.
    :param _origin: Test-local origin configured by the test.
    """

    return _curl.run_for(
        ats,
        (
            f"--silent --insecure --interface {client} --noproxy does-not-match "
            f"--proxy 'http://127.0.0.1:{ats.http_port}' --output /dev/null "
            f"--write-out 'http_code=%{{http_code}} http_connect=%{{http_connect}}\n' "
            f"'https://127.0.0.1:{_origin.https_port}/'"
        ),
    )


def sni_tunnel(ats: ATS, client: str, *, _curl: Curl) -> CommandResult:
    """Fetch through the SNI tunnel_route from the given client address.

    :param ats: Traffic Server instance holding the tunnel route.
    :param client: Local source address curl binds to.
    :param _curl: Test-local curl configured by the test.
    """

    return _curl.run_for(
        ats,
        (
            f"--silent --insecure --interface {client} "
            f"--resolve 'tunnel.example.com:{ats.https_port}:127.0.0.1' --output /dev/null "
            f"--write-out 'http_code=%{{http_code}}\n' 'https://tunnel.example.com:{ats.https_port}/'"
        ),
    )


def proxied(ats: ATS, client: str, method: str, *, _curl: Curl, _origin: OriginServer) -> CommandResult:
    """Send one plain HTTP request through the proxy from the given client address.

    :param ats: Traffic Server instance acting as the forward proxy.
    :param client: Local source address curl binds to.
    :param method: Request method.
    :param _curl: Test-local curl configured by the test.
    :param _origin: Test-local origin configured by the test.
    """

    return _curl.run_for(
        ats,
        (
            f"--silent --interface {client} --noproxy does-not-match -X {method} "
            f"--proxy 'http://127.0.0.1:{ats.http_port}' --output /dev/null "
            f"--write-out 'http_code=%{{http_code}}\n' 'http://127.0.0.1:{_origin.http_port}/'"
        ),
    )


def test_connect_inbound_acl(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The default ip_allow.yaml denies CONNECT from clients outside localhost, and both documented
    opt-ins allow it again.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    if curl.uses_uds:
        pytest.skip("inbound CONNECT ACL coverage binds client addresses on a TCP listener")
    _origin = configure_origin(services)
    _default = configure_ats(ats_factory, "default", default_ip_allow(ALLOW_LOOPBACK_ORIGIN), _origin=_origin)
    _opt_in = configure_ats(ats_factory, "opt-in", default_ip_allow(ALLOW_LOOPBACK_ORIGIN, ALLOW_CLIENT_CONNECT), _origin=_origin)
    _open = configure_ats(ats_factory, "open", without_connect_deny(default_ip_allow(ALLOW_LOOPBACK_ORIGIN)), _origin=_origin)

    _origin.start()
    _default.start()
    _opt_in.start()
    _open.start()

    # Localhost keeps every method, CONNECT included.
    result = connect(_default, "127.0.0.1", _curl=curl, _origin=_origin)
    assert result.returncode == 0, result.output
    assert "http_code=200 http_connect=200" in result.stdout

    # Any other client is refused at the inbound rule, before an upstream connection exists.
    result = connect(_default, OUTSIDE_CLIENT, _curl=curl, _origin=_origin)
    assert result.returncode in (7, 56), result.output
    assert "http_code=000 http_connect=403" in result.stdout
    # Debug output goes to stderr by default, which the harness captures as traffic.out.
    wait_for_file_lines(_default.traffic_out, r"denial for 'CONNECT' from 127\.0\.0\.2", 1)

    # The default rule denies only its methods: a plain GET from the same client is proxied.
    result = proxied(_default, OUTSIDE_CLIENT, "GET", _curl=curl, _origin=_origin)
    assert result.returncode == 0, result.output
    assert "http_code=200" in result.stdout

    # An SNI tunnel_route synthesizes a CONNECT but skips the inbound method check.
    result = sni_tunnel(_default, OUTSIDE_CLIENT, _curl=curl)
    assert result.returncode == 0, result.output
    assert "http_code=200" in result.stdout

    # The documented opt-in rule lets that client network tunnel again and still denies the
    # other default methods.
    result = connect(_opt_in, OUTSIDE_CLIENT, _curl=curl, _origin=_origin)
    assert result.returncode == 0, result.output
    assert "http_code=200 http_connect=200" in result.stdout
    result = proxied(_opt_in, OUTSIDE_CLIENT, "TRACE", _curl=curl, _origin=_origin)
    assert result.returncode == 0, result.output
    assert "http_code=403" in result.stdout
    wait_for_file_lines(_opt_in.traffic_out, r"denial for 'TRACE' from 127\.0\.0\.2", 1)

    # Removing CONNECT from the default deny lists lets any client tunnel.
    result = connect(_open, OUTSIDE_CLIENT, _curl=curl, _origin=_origin)
    assert result.returncode == 0, result.output
    assert "http_code=200 http_connect=200" in result.stdout
