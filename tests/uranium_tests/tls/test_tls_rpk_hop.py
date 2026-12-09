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

import os
import re
import signal
from collections.abc import Sequence
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from tools.uranium.services import (
    ATS,
    ATSFactory,
    CommandResult,
    Curl,
    OriginServer,
    ServiceFactory,
    wait_for_file_lines,
    wait_for_metric,
)

from ..jsonrpc.config_reload_helpers import reload_task_statuses

SSL_DIRECTORY = Path(__file__).parent / "ssl"

# The single-entry ssl_multicert.yaml both tiers serve their inbound TLS from. server.pubkey.pem is
# this certificate's public key, so it is what the pinning scenarios pin.
DEFAULT_MULTICERT_ENTRY = {"dest_ip": "*", "ssl_cert_name": "server.pem", "ssl_key_name": "server.key"}

# A different trusted set that still contains server.pem's key, so a connection pinned against it
# succeeds and only the set's identity changes.
WIDENED_PIN_SET = (SSL_DIRECTORY / "server.pubkey.pem").read_text() + (SSL_DIRECTORY / "server.wrongpubkey.pem").read_text()

NEW_ORIGIN_SESSION = "new session to origin server"
PIN_MISMATCH = r"Origin authenticated with a raw public key \(RFC 7250\), pin match=no"
REUSED_ORIGIN_SESSION = "reused session to origin server"

# The reload task that must run when a pinned set's file changes, keyed by where the set is configured.
PIN_RELOAD_TASK = {"sni.yaml": "sni.yaml", "records.yaml": "SSLConfig"}

# How a pooled connection opened under PERMISSIVE came about: its handshake, and the protocols the edge
# offered toward the parent. Over HTTP/2 the session is multiplexed: it stays in the pool while it carries
# requests, so a request that passes the check shares it rather than taking it out. A resumed session
# carries its verify result whatever protocol runs over it, so the HTTP/2 case uses a full handshake only.
POOLED_CONNECTION = pytest.mark.parametrize(
    ("handshake", "origin_alpn"),
    (("full", "http/1.1"), ("resumed", "http/1.1"), ("full", "h2,http/1.1")),
    ids=("full-http1", "resumed-http1", "full-h2"),
)


@pytest.fixture(autouse=True)
def require_rpk(ats_factory: ATSFactory) -> None:
    """Skip where RPK is not compiled in, which depends on the linked TLS library.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    if not ats_factory.has_feature("TS_USE_RPK"):
        pytest.skip("ATS was built without raw public key support")


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the clear-text origin behind the parent tier.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("server")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: www.example.com\r\n\r\n", "timestamp": "1469733493.993", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "timestamp": "1469733493.993", "body": "origin response"},
    )
    return origin


def configure_parent(
    ats_factory: ATSFactory,
    name: str,
    origin: OriginServer,
    *,
    rpk_enabled: bool,
    client_rpk_ca_file: str | None = None,
    client_cert_level: int = 0,
    client_ca_file: str | None = None,
    sni_client_ca_file: str | None = None,
    sni_client_rpk_ca_file: str | None = None,
    server_cert: str = "server.pem",
    server_key: str = "server.key",
    plugin: str | None = None,
) -> ATS:
    """Configure an upstream (parent) ATS that terminates TLS from the edge and forwards to the origin.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique ATS name within the test.
    :param origin: Origin the parent forwards to.
    :param rpk_enabled: Whether the parent offers its raw public key alongside X.509.
    :param client_rpk_ca_file: File of trusted client raw public keys
        (proxy.config.ssl.CA.rpk.filename) that pins the edge's key for mTLS, or None for no pinning.
    :param client_cert_level: proxy.config.ssl.client.certification_level; 2 requires a client
        certificate and 0 leaves the record unset.
    :param client_ca_file: CA bundle that X.509 client certificates are verified against.
    :param sni_client_ca_file: CA bundle carried by a sni.yaml verify_client action as a
        per-connection override, which is what installs a per-connection verify store.
    :param sni_client_rpk_ca_file: Trusted client raw public keys the same sni.yaml entry names
        (verify_client_rpk_ca), so that its connections pin raw public keys as well. Requires
        sni_client_ca_file, which writes that entry.
    :param server_cert: Certificate the parent serves, and whose key it offers as a raw public key.
    :param server_key: Private key for server_cert.
    :param plugin: plugin.config line for a test plugin to load, or None.
    """

    assert sni_client_rpk_ca_file is None or sni_client_ca_file is not None, (
        "this helper writes the sni.yaml entry only with sni_client_ca_file"
    )
    ats = ats_factory.create(name, enable_tls=True, enable_cache=False)
    ats.copy_to_ssl(SSL_DIRECTORY / server_cert, SSL_DIRECTORY / server_key)
    load_test_plugin(ats, plugin)
    for filename in (client_rpk_ca_file, client_ca_file, sni_client_ca_file, sni_client_rpk_ca_file):
        if filename is not None:
            ats.copy_to_ssl(SSL_DIRECTORY / filename)
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}")

    entry: dict[str, object] = dict(DEFAULT_MULTICERT_ENTRY, ssl_cert_name=server_cert, ssl_key_name=server_key)
    if rpk_enabled:
        entry["ssl_rpk_enabled"] = 1
    ats.set_ssl_multicert_yaml({"ssl_multicert": [entry]})

    if sni_client_ca_file is not None:
        # Keyed on the name in server.pem, which is the SNI the client sends. An IP literal is never
        # sent as SNI, so an entry keyed on one could not match.
        ats.write_config_file(
            "sni.yaml",
            "sni:\n"
            "- fqdn: random.server.com\n"
            "  verify_client: STRICT\n"
            f"  verify_client_ca_certs: {ats.ssl_directory / sni_client_ca_file}\n"
            + (f"  verify_client_rpk_ca: {sni_client_rpk_ca_file}\n" if sni_client_rpk_ca_file is not None else ""),
        )

    records: dict[str, object] = {
        "proxy.config.diags.debug.enabled": 1,
        "proxy.config.diags.debug.tags": "ssl_verify|ssl_load",
    }
    if client_rpk_ca_file is not None or client_cert_level:
        records["proxy.config.ssl.CA.cert.path"] = str(ats.ssl_directory)
    if client_cert_level:
        records["proxy.config.ssl.client.certification_level"] = client_cert_level
    if client_ca_file is not None:
        records["proxy.config.ssl.CA.cert.filename"] = client_ca_file
    if client_rpk_ca_file is not None:
        # Deliberately bare, so it has to resolve against proxy.config.ssl.CA.cert.path as
        # proxy.config.ssl.CA.cert.filename does.
        records["proxy.config.ssl.CA.rpk.filename"] = client_rpk_ca_file
    ats.records.update(records)
    return ats


def configure_edge(
    ats_factory: ATSFactory,
    name: str,
    parent: ATS,
    pin_file: str | None,
    *,
    policy: str = "ENFORCED",
    offer_client_rpk: bool = False,
    offer_client_x509: bool = False,
    client_cert: str = "server.pem",
    client_key: str = "server.key",
    server_ca_file: str | None = None,
    extra_remap_rules: Sequence[str] = (),
    properties: str = "SIGNATURE",
    plugin: str | None = None,
    offer_client_rpk_without_key: bool = False,
    global_pin_file: str | None = None,
) -> ATS:
    """Configure a downstream (edge) ATS that connects to the parent over TLS, pinning its raw public key.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique ATS name within the test.
    :param parent: Parent the edge forwards to.
    :param pin_file: Trusted parent raw public keys (sni.yaml verify_server_rpk_ca), or None for no pin.
    :param policy: proxy.config.ssl.client.verify.server.policy toward the parent.
    :param offer_client_rpk: Offer a raw public key derived from server.pem/server.key, the same
        identity the edge serves inbound, as the edge's client credential toward the parent.
    :param offer_client_x509: Offer the classic X.509 client certificate named by client_cert
        instead.
    :param client_cert: X.509 client certificate offered when offer_client_x509 is set.
    :param client_key: Private key for client_cert.
    :param server_ca_file: CA bundle the parent's X.509 chain is verified against.
    :param extra_remap_rules: remap.config rules matched ahead of the catch-all rule to the parent.
    :param properties: proxy.config.ssl.client.verify.server.properties toward the parent.
    :param plugin: plugin.config line for a test plugin to load, or None.
    :param offer_client_rpk_without_key: Set client_rpk_enabled with no client certificate or key
        anywhere, so there is nothing to offer.
    :param global_pin_file: Trusted parent raw public keys for every next hop without its own
        (proxy.config.ssl.client.CA.rpk.filename), or None for none.
    """

    ats = ats_factory.create(name, enable_tls=True, enable_cache=False)
    ats.copy_to_ssl(
        SSL_DIRECTORY / "server.pem",
        SSL_DIRECTORY / "server.key",
        SSL_DIRECTORY / "server.pubkey.pem",
        SSL_DIRECTORY / "server.wrongpubkey.pem",
    )
    if client_cert != "server.pem":
        ats.copy_to_ssl(SSL_DIRECTORY / client_cert, SSL_DIRECTORY / client_key)
    if server_ca_file is not None:
        ats.copy_to_ssl(SSL_DIRECTORY / server_ca_file)
    load_test_plugin(ats, plugin)
    ats.remap_config.add_lines(list(extra_remap_rules) + [f"map / https://127.0.0.1:{parent.https_port}"])
    ats.set_ssl_multicert_yaml({"ssl_multicert": [dict(DEFAULT_MULTICERT_ENTRY)]})
    ats.records.update(
        {
            "proxy.config.ssl.client.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.client.private_key.path": str(ats.ssl_directory),
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "ssl_verify|ssl.origin_session_cache",
            "proxy.config.ssl.client.verify.server.policy": policy,
            # SIGNATURE by default, pinning the exact key instead of matching a name: a raw public key
            # carries no SAN.
            "proxy.config.ssl.client.verify.server.properties": properties,
        }
    )
    if server_ca_file is not None:
        ats.records.update(
            {
                "proxy.config.ssl.client.CA.cert.path": str(ats.ssl_directory),
                "proxy.config.ssl.client.CA.cert.filename": server_ca_file,
            }
        )
    if global_pin_file is not None:
        # Deliberately bare, so it has to resolve against proxy.config.ssl.client.CA.cert.path as
        # proxy.config.ssl.client.CA.cert.filename does.
        ats.records.update(
            {
                "proxy.config.ssl.client.CA.cert.path": str(ats.ssl_directory),
                "proxy.config.ssl.client.CA.rpk.filename": global_pin_file,
            }
        )
    if pin_file is not None or offer_client_rpk or offer_client_x509 or offer_client_rpk_without_key:
        sni_lines = ["sni:", "- fqdn: 127.0.0.1"]
        if pin_file is not None:
            sni_lines.append(f"  verify_server_rpk_ca: {ats.ssl_directory / pin_file}")
        if offer_client_rpk:
            sni_lines += [
                "  client_cert: server.pem",
                "  client_key: server.key",
                "  client_rpk_enabled: true",
            ]
        elif offer_client_x509:
            sni_lines += [
                f"  client_cert: {client_cert}",
                f"  client_key: {client_key}",
            ]
        elif offer_client_rpk_without_key:
            sni_lines.append("  client_rpk_enabled: true")
        ats.write_config_file("sni.yaml", "\n".join(sni_lines) + "\n")
    return ats


def configure_pinning_edge(ats_factory: ATSFactory, name: str, parent: ATS, pin_source: str) -> ATS:
    """Configure an edge that pins server.pubkey.pem, the parent's key, from sni.yaml or records.yaml.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique ATS name within the test.
    :param parent: Parent the edge forwards to.
    :param pin_source: "sni.yaml" for verify_server_rpk_ca, or "records.yaml" for
        proxy.config.ssl.client.CA.rpk.filename.
    """

    if pin_source == "sni.yaml":
        return configure_edge(ats_factory, name, parent, "server.pubkey.pem")
    return configure_edge(ats_factory, name, parent, None, global_pin_file="server.pubkey.pem")


def limit_hop_tls_version(edge: ATS, tls_version: str) -> None:
    """Hold the edge's outbound connections, and so the hop to the parent, to one TLS version.

    :param edge: Edge tier.
    :param tls_version: "1.3", or "1.2" to disable outbound TLS 1.3.
    """

    if tls_version == "1.2":
        edge.records.update({"proxy.config.ssl.client.TLSv1_3.enabled": 0})


def load_test_plugin(ats: ATS, plugin: str | None) -> None:
    """Load one of the test plugins built under tests/tools/plugins.

    :param ats: Traffic Server instance to load it into.
    :param plugin: plugin.config line, beginning with the plugin's file name, or None for none.
    """

    if plugin is None:
        return
    ats.copy_custom_plugin(f"{{AtsTestPluginsDir}}/{plugin.split()[0]}")
    ats.plugin_config.add_line(plugin)


def start_hop(origin: OriginServer, parent: ATS, edge: ATS) -> None:
    """Start the origin, then each tier after the one it forwards to.

    :param origin: Origin behind the parent.
    :param parent: Parent tier.
    :param edge: Edge tier.
    """

    origin.start()
    parent.start()
    edge.start()


def request_through(curl: Curl, edge: ATS) -> CommandResult:
    """Send one request to the edge's TLS listener.

    A rejected hop still returns a 5xx from the edge rather than a transport error, so curl
    succeeds either way and the body says whether the origin was reached.

    :param curl: Curl command runner.
    :param edge: Edge tier receiving the request.
    """

    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/", timeout=30)
    assert result.returncode == 0, result.output
    return result


def stop_tiers(*tiers: ATS) -> None:
    """Stop each tier so its logs are complete before they are inspected.

    Stopping also fails the test if a tier exited on its own while serving the request.

    :param tiers: ATS instances to stop, closest to the client first.
    """

    for tier in tiers:
        tier.stop()


def assert_log_contains(log: Path, expression: str, explanation: str) -> None:
    """Require a regular expression to match somewhere in a log.

    :param log: Log file to search.
    :param expression: Regular expression searched for.
    :param explanation: Why the match is required, reported on failure.
    """

    content = log.read_text(errors="replace")
    assert re.search(expression, content), f"{explanation}: {expression!r} not found in {log}\n{content}"


def assert_log_excludes(log: Path, expression: str, explanation: str) -> None:
    """Require a regular expression to match nowhere in a log.

    :param log: Log file to search.
    :param expression: Regular expression that must not match.
    :param explanation: Why the match is forbidden, reported on failure.
    """

    content = log.read_text(errors="replace")
    match = re.search(expression, content)
    assert match is None, f"{explanation}: {expression!r} matched {match.group(0)!r} in {log}"


def rewrite_watched_file(path: Path, content: str) -> None:
    """Rewrite a file ATS watches so that the next reload notices it.

    :param path: File to rewrite in place.
    :param content: New contents, which may equal the old ones.
    """

    old_mtime = path.stat().st_mtime
    path.write_text(content)
    # Two writes within one modification-time tick would otherwise look unchanged.
    os.utime(path, (old_mtime + 2, old_mtime + 2))


def reload_config(ats: ATS, token: str) -> dict[str, str]:
    """Reload ATS's configuration and wait for the reload to finish.

    :param ats: Running Traffic Server instance.
    :param token: Reload token, unique within the test.
    :return: The status of every task in the reload, keyed by description and file name.
    """

    result = ats.traffic_ctl("config", "reload", "-m", "-t", token, "-w", "1", "-r", "0.5", "-T", "30s")
    assert result.returncode == 0, result.output
    return reload_task_statuses(ats, token)


def inbound_handshakes(ats: ATS) -> int:
    """Count the TLS handshakes an ATS instance has completed as a server.

    :param ats: Running Traffic Server instance.
    """

    result = ats.traffic_ctl("metric", "get", "proxy.process.ssl.total_success_handshake_count_in")
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def assert_hop_protocol(parent: ATS, origin_alpn: str) -> None:
    """Check that the edge's connections to the parent ran the protocol the test asked for.

    Without this, a parent that refused HTTP/2 would quietly turn an HTTP/2 case into an HTTP/1.1 one.

    :param parent: Parent tier the edge connects to.
    :param origin_alpn: Protocols the edge offers toward the parent.
    """

    result = parent.traffic_ctl("metric", "get", "proxy.process.http2.total_client_connections")
    assert result.returncode == 0, result.output
    h2_connections = int(result.stdout.split()[-1])
    if origin_alpn.startswith("h2"):
        assert h2_connections > 0, "the edge should have reached the parent over HTTP/2"
    else:
        assert h2_connections == 0, "the edge should have reached the parent over HTTP/1.1"


def origin_reuses(ats: ATS) -> int:
    """Count the requests an ATS instance has sent over an origin connection taken from its session pool.

    A refused handshake leaves no trace in the next hop's handshake count, so this is what tells a
    request that opened a connection of its own from one that reused a pooled connection.

    :param ats: Running Traffic Server instance.
    """

    result = ats.traffic_ctl("metric", "get", "proxy.process.http.origin.reuse")
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def tls_errors(ats: ATS) -> int:
    """Count the TLS failures an ATS instance has had, an outbound handshake it refused among them.

    :param ats: Running Traffic Server instance.
    """

    result = ats.traffic_ctl("metric", "get", "proxy.process.ssl.ssl_error_ssl")
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def origin_session_lookup_keys(log: Path, count: int) -> list[str]:
    """Wait for and return the edge's origin session cache lookup keys, oldest first.

    :param log: The edge's traffic.out.
    :param count: Number of lookups expected so far.
    """

    content = wait_for_file_lines(log, "origin session cache lookup key = ", count)
    return re.findall(r"origin session cache lookup key = (\S+)", content)


@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
def test_rpk_hop_pin_matches(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tls_version: str) -> None:
    """Both hops speak RPK and the pin matches, so RPK is negotiated and accepted.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param tls_version: TLS version of the hop between the edge and the parent.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_ok", parent, "server.pubkey.pem")
    edge.records.update({"proxy.config.ssl.origin_session_cache.enabled": 1})
    limit_hop_tls_version(edge, tls_version)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the request should succeed end to end"
    assert_log_contains(
        edge.traffic_out,
        "Origin authenticated with a raw public key .*pin match=yes",
        "the hop should use RPK, not fall back to X.509",
    )
    # The pinned set identifies the connection in the origin session cache, so a session it
    # authenticated cannot be resumed once the configuration names a different set. A resumed
    # handshake never re-presents the key, so the pin check could not catch that afterwards.
    assert_log_contains(
        edge.traffic_out,
        "origin session cache lookup key = .*:[0-9a-f]{64}",
        "the pinned key set must identify the cached origin session",
    )


def test_rpk_hop_falls_back_to_x509(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """An edge configured for RPK falls back to X.509 against a parent without RPK support.

    This is the steady state for the whole duration of a rolling upgrade. It covers negotiation
    only: the edge does not trust server.pem, so the chain check fails and PERMISSIVE is what lets
    the request through. The outbound X.509 fallback tests cover the chain verdict under ENFORCED.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_x509", origin, rpk_enabled=False)
    edge = configure_edge(ats_factory, "edge_fallback", parent, "server.pubkey.pem", policy="PERMISSIVE")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the request should still succeed"
    # No RPK was negotiated, so the RPK branch must never run for this hop.
    assert_log_excludes(
        edge.traffic_out, "Origin authenticated with a raw public key", "the hop should quietly negotiate X.509 instead"
    )


def test_rpk_hop_pin_mismatch_enforced(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A pin that does not match the parent's key is fatal under ENFORCED.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_badpin", parent, "server.wrongpubkey.pem")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "the request must not be served"
    assert_log_contains(
        edge.traffic_out, "Origin authenticated with a raw public key .*pin match=no", "the offered key should not match the pin"
    )
    # Warning() goes to diags.log; traffic.out only carries Dbg() debug output.
    assert_log_contains(
        edge.diags_log,
        "Origin raw public key did not match any trusted key. Action=Terminate",
        "an unmatched pin must terminate the connection under ENFORCED",
    )


def test_rpk_hop_pin_mismatch_permissive(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The same pin mismatch under PERMISSIVE is warned about, but the request is still served.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_badpin_permissive", parent, "server.wrongpubkey.pem", policy="PERMISSIVE")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the request should still be served"
    assert_log_contains(
        edge.diags_log,
        "Origin raw public key did not match any trusted key. Action=Continue",
        "an unmatched pin must only warn under PERMISSIVE",
    )


@pytest.mark.parametrize(
    "pin_file,served", (("server.pubkey.pem", True), ("server.wrongpubkey.pem", False)), ids=("match", "mismatch")
)
def test_rpk_hop_global_pin(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, pin_file: str, served: bool) -> None:
    """With no sni.yaml entry for the parent, its key is pinned against the records.yaml set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param pin_file: The edge's global trusted set.
    :param served: Whether that set trusts the parent's key.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_global_pin", parent, None, global_pin_file=pin_file)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert ("origin response" in result.output) == served, result.output
    assert_log_contains(
        edge.traffic_out,
        f"Origin authenticated with a raw public key .*pin match={'yes' if served else 'no'}",
        "the hop should use RPK and pin the key against the global set",
    )


@pytest.mark.parametrize(
    "sni_pin_file,global_pin_file,served",
    (
        ("server.pubkey.pem", "server.wrongpubkey.pem", True),
        ("server.wrongpubkey.pem", "server.pubkey.pem", False),
    ),
    ids=("sni_trusts", "sni_distrusts"),
)
def test_rpk_hop_sni_pin_overrides_global(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, sni_pin_file: str, global_pin_file: str, served: bool
) -> None:
    """A next hop's sni.yaml trusted set replaces the records.yaml one rather than adding to it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param sni_pin_file: The verify_server_rpk_ca of the edge's sni.yaml entry for the parent.
    :param global_pin_file: The edge's global trusted set.
    :param served: Whether the sni.yaml set trusts the parent's key.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_sni_over_global", parent, sni_pin_file, global_pin_file=global_pin_file)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert ("origin response" in result.output) == served, result.output
    assert_log_contains(
        edge.traffic_out,
        f"Origin authenticated with a raw public key .*pin match={'yes' if served else 'no'}",
        "the key must be pinned against the sni.yaml set, not the records.yaml one",
    )


def test_rpk_hop_sni_entry_without_pin_uses_global(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A next hop whose sni.yaml entry names no trusted keys is pinned against the records.yaml set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    # The entry exists only to offer the edge's own raw public key.
    edge = configure_edge(
        ats_factory, "edge_entry_without_pin", parent, None, offer_client_rpk=True, global_pin_file="server.pubkey.pem"
    )
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, result.output
    assert_log_contains(
        edge.traffic_out,
        "Origin authenticated with a raw public key .*pin match=yes",
        "the hop should use RPK and pin the key against the global set",
    )


def test_rpk_hop_unloadable_global_pin_set_trusts_nothing(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A records.yaml pin set that fails to load fails the reload and trusts no key through it.

    The edge does not trust the parent's certificate either, so once the set is gone nothing
    authenticates the parent, and restoring the file brings the hop back.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_unloadable_pin", parent, None, global_pin_file="server.pubkey.pem")
    # A new connection per request, with no session to resume, so each request is authenticated
    # against the set in force.
    edge.records.update(
        {
            "proxy.config.http.server_session_sharing.match": "none",
            "proxy.config.ssl.origin_session_cache.enabled": 0,
        }
    )
    # The malformed file is reported as errors, which is what this test expects.
    edge.allow_errors(
        r"failed to read a PEM block|failed to load the raw public keys proxy\.config\.ssl\.client\.CA\.rpk\.filename"
    )
    start_hop(origin, parent, edge)
    pin_file = edge.ssl_directory / "server.pubkey.pem"
    pin_set = pin_file.read_text()

    assert "origin response" in request_through(curl, edge).output, "the loaded set should trust the parent's key"

    rewrite_watched_file(pin_file, "not a public key\n")
    result = edge.traffic_ctl("config", "reload", "-m", "-t", "unloadable-pin-set", "-w", "1", "-r", "0.5", "-T", "30s")
    assert result.returncode == 2, result.output
    statuses = reload_task_statuses(edge, "unloadable-pin-set")
    assert statuses.get("SSLConfig") == "fail", statuses
    assert "origin response" not in request_through(curl, edge).output, "no key may be trusted through a set that failed to load"
    # With no set loaded, no raw public key is negotiated, so the hop fails on the parent's untrusted
    # certificate rather than on a pin check.
    wait_for_file_lines(edge.diags_log, r"Core server certificate verification failed.*Action=Terminate", 1)

    rewrite_watched_file(pin_file, pin_set)
    statuses = reload_config(edge, "restored-pin-set")
    assert statuses.get("SSLConfig") == "success", statuses
    assert "origin response" in request_through(curl, edge).output, "the restored set should trust the parent's key again"
    stop_tiers(edge, parent)


def txn_pin_rule(parent: ATS, prefix: str, pin_file: str, ca_path: Path | None = None) -> str:
    """Build a remap rule whose transactions override the edge's trusted parent keys.

    :param parent: Parent the rule forwards to.
    :param prefix: Request path prefix the rule matches, such as "/override/".
    :param pin_file: The transactions' proxy.config.ssl.client.CA.rpk.filename.
    :param ca_path: The transactions' proxy.config.ssl.client.CA.cert.path, or None to keep the
        edge's own.
    """

    rule = (
        f"map {prefix} https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
        f" @pparam=proxy.config.ssl.client.CA.rpk.filename={pin_file}"
    )
    if ca_path is not None:
        rule += f" @pparam=proxy.config.ssl.client.CA.cert.path={ca_path}"
    return rule


def request_path_through(curl: Curl, edge: ATS, path: str) -> CommandResult:
    """Send one request for a path to the edge's TLS listener.

    :param curl: Curl command runner.
    :param edge: Edge tier receiving the request.
    :param path: Request path, such as "/override/".
    """

    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}{path}", timeout=30)
    assert result.returncode == 0, result.output
    return result


@pytest.mark.parametrize(
    "txn_pin_file,sni_pin_file,global_pin_file",
    (
        ("server.pubkey.pem", "server.wrongpubkey.pem", None),
        ("server.wrongpubkey.pem", "server.pubkey.pem", None),
        ("server.pubkey.pem", None, "server.wrongpubkey.pem"),
        ("server.wrongpubkey.pem", None, "server.pubkey.pem"),
    ),
    ids=("trusts_over_sni", "distrusts_over_sni", "trusts_over_global", "distrusts_over_global"),
)
def test_rpk_hop_txn_pin_takes_precedence(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    curl: Curl,
    txn_pin_file: str,
    sni_pin_file: str | None,
    global_pin_file: str | None,
) -> None:
    """A transaction's trusted parent keys replace the sni.yaml and records.yaml sets, as for X.509.

    Each case pairs a transaction set with an sni.yaml or records.yaml set that decides the other way,
    so a request outside the overriding rule checks that the replaced set is in force there.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param txn_pin_file: The overriding rule's proxy.config.ssl.client.CA.rpk.filename.
    :param sni_pin_file: The verify_server_rpk_ca of the edge's sni.yaml entry, or None.
    :param global_pin_file: The edge's global trusted set, or None.
    """

    served = txn_pin_file == "server.pubkey.pem"
    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_txn_pin",
        parent,
        sni_pin_file,
        global_pin_file=global_pin_file,
        extra_remap_rules=[txn_pin_rule(parent, "/override/", txn_pin_file)],
    )
    # A new connection per request, with no session to resume, so each request is authenticated
    # against its own set.
    edge.records.update(
        {
            "proxy.config.ssl.client.CA.cert.path": str(edge.ssl_directory),
            "proxy.config.http.server_session_sharing.match": "none",
            "proxy.config.ssl.origin_session_cache.enabled": 0,
        }
    )
    start_hop(origin, parent, edge)

    replaced = request_through(curl, edge)
    overriding = request_path_through(curl, edge, "/override/")
    stop_tiers(edge, parent)

    assert ("origin response" in replaced.output) != served, "outside the rule, the replaced set should decide"
    assert ("origin response" in overriding.output) == served, "under the rule, the transaction's set should decide"


def test_rpk_hop_txn_pin_resolves_against_txn_ca_path(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A relative transaction pin file resolves against the transaction's own CA path override.

    The edge's records.yaml CA path, left at its default, does not hold the file, so the hop works
    only if the transaction's proxy.config.ssl.client.CA.cert.path is the base.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_txn_ca_path",
        parent,
        None,
        extra_remap_rules=[txn_pin_rule(parent, "/override/", "server.pubkey.pem", ca_path=SSL_DIRECTORY)],
    )
    start_hop(origin, parent, edge)

    result = request_path_through(curl, edge, "/override/")
    stop_tiers(edge, parent)

    assert "origin response" in result.output, result.output
    assert_log_contains(
        edge.traffic_out,
        r"Origin authenticated with a raw public key .*pin match=yes",
        "the key should be pinned against the file under the transaction's CA path",
    )


def test_rpk_hop_unloadable_txn_pin_set_trusts_nothing(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A transaction pin file that cannot be loaded trusts no key, rather than falling back to another set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_txn_unloadable",
        parent,
        "server.pubkey.pem",
        global_pin_file="server.pubkey.pem",
        extra_remap_rules=[txn_pin_rule(parent, "/override/", "missing.pubkey.pem")],
    )
    edge.records.update(
        {
            "proxy.config.http.server_session_sharing.match": "none",
            "proxy.config.ssl.origin_session_cache.enabled": 0,
        }
    )
    # The missing file is reported as errors, by the TLS library as well, which is what this test expects.
    edge.allow_errors(
        r"(?i)no[ _]such[ _]file|failed to open trusted raw public key file|failed to load the raw public keys a transaction's"
    )
    start_hop(origin, parent, edge)

    assert "origin response" in request_through(curl, edge).output, "outside the rule, the parent's key is trusted"
    assert "origin response" not in request_path_through(curl, edge, "/override/").output, (
        "no key may be trusted through a transaction set that failed to load"
    )
    stop_tiers(edge, parent)
    assert_log_contains(
        edge.diags_log,
        r"failed to load the raw public keys a transaction's proxy\.config\.ssl\.client\.CA\.rpk\.filename names",
        "the unloadable file should be reported",
    )


def test_rpk_hop_pooled_connection_checked_against_txn_pin(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A pooled origin connection carries a request only if that request's own trusted set has its key.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_txn_pool",
        parent,
        "server.pubkey.pem",
        extra_remap_rules=[
            txn_pin_rule(parent, "/trusting/", "server.pubkey.pem"),
            txn_pin_rule(parent, "/distrusting/", "server.wrongpubkey.pem"),
        ],
    )
    # The pool is per thread, so one thread keeps every request in reach of the pooled connection.
    edge.records.update(
        {
            "proxy.config.ssl.client.CA.cert.path": str(edge.ssl_directory),
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
        }
    )
    start_hop(origin, parent, edge)

    assert "origin response" in request_through(curl, edge).output
    assert "origin response" in request_path_through(curl, edge, "/trusting/").output
    assert inbound_handshakes(parent) == 1, "a request whose own set trusts the key should reuse the pooled connection"
    result = request_path_through(curl, edge, "/distrusting/")
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a request whose own set lacks the key must not reuse the connection"
    assert_log_contains(
        edge.diags_log,
        "Origin raw public key did not match any trusted key. Action=Terminate",
        "the request must be refused by a new handshake against its own set",
    )


@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
def test_rpk_hop_mtls_pin_matches(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tls_version: str) -> None:
    """The parent requires and pins the edge's raw public key, and the pin matches.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param tls_version: TLS version of the hop between the edge and the parent.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory, "parent_mtls", origin, rpk_enabled=True, client_rpk_ca_file="server.pubkey.pem", client_cert_level=2
    )
    edge = configure_edge(ats_factory, "edge_mtls", parent, "server.pubkey.pem", offer_client_rpk=True)
    limit_hop_tls_version(edge, tls_version)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the request should succeed once the edge's raw public key matches the pin"
    # Without this, an edge falling back to its X.509 client certificate would pass too.
    assert_log_contains(
        parent.traffic_out,
        "Client authenticated with a raw public key .*pin match=yes",
        "the edge must have authenticated with its raw public key",
    )
    assert_log_excludes(parent.diags_log, "client raw public key did not match any trusted key", "a matching pin must not warn")


def test_rpk_hop_mtls_pin_mismatch(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A required client raw public key that does not match the pin is always fatal.

    Unlike verify_server_policy, inbound mTLS has no PERMISSIVE equivalent that only warns.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory,
        "parent_mtls_badpin",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.wrongpubkey.pem",
        client_cert_level=2,
    )
    edge = configure_edge(ats_factory, "edge_mtls_badpin", parent, "server.pubkey.pem", offer_client_rpk=True)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "the request must not be served"
    assert_log_contains(
        parent.diags_log, "client raw public key did not match any trusted key", "the offered client key should not match the pin"
    )


def test_rpk_hop_mtls_x509_fallback(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A classic X.509 client certificate still verifies on a connection that pins client raw public keys.

    Installing custom_verify, without which the RPK branch cannot run at all, disables BoringSSL's automatic
    X.509 verification for the connection, so ssl_custom_verify_client_callback()'s X.509 fallback has
    to accept the chain itself from BoringSSL's already-parsed copy.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    # server.pem is self-signed, so trusting it directly lets the edge's client certificate, the
    # same file, verify.
    parent = configure_parent(
        ats_factory,
        "parent_mtls_x509",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.pubkey.pem",
        client_cert_level=2,
        client_ca_file="server.pem",
    )
    edge = configure_edge(ats_factory, "edge_mtls_x509", parent, "server.pubkey.pem", offer_client_x509=True)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "a valid X.509 client cert should still verify where raw public keys are pinned"
    # Confirms the verification this connection needs engaged, rather than another path accepting the
    # chain. BoringSSL must take its custom_verify fallback; OpenSSL has no such split: one classic
    # callback handles both RPK and X.509.
    expected_callback = (
        "Callback: custom verify client cert" if "BoringSSL" in ats_factory.tls_library() else "Callback: verify client cert"
    )
    assert_log_contains(parent.traffic_out, expected_callback, "the client-cert verify callback for this connection must run")
    assert_log_excludes(
        parent.traffic_out, "client certificate chain verification failed", "the X.509 fallback must accept a validly-signed chain"
    )
    assert_log_excludes(
        parent.traffic_out,
        "Client authenticated with a raw public key",
        "this connection must take the X.509 path, not the RPK one",
    )


def test_rpk_hop_mtls_x509_untrusted(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The X.509 fallback rejects a client chain from a CA the parent does not trust.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory,
        "parent_mtls_untrusted",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.pubkey.pem",
        client_cert_level=2,
        client_ca_file="server.pem",
    )
    edge = configure_edge(
        ats_factory,
        "edge_mtls_untrusted",
        parent,
        "server.pubkey.pem",
        offer_client_x509=True,
        client_cert="signed-foo.pem",
        client_key="signed-foo.key",
    )
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a client cert from an untrusted CA must not authenticate"
    # Assert on the reason, not just the outcome: an edge that sent no client certificate at all
    # would also be rejected, by the empty-chain early return, without running the verification
    # under test.
    assert_log_contains(
        parent.traffic_out,
        "client certificate chain verification failed: unable to get local issuer certificate",
        "the chain must be rejected for having no trusted issuer",
    )


def test_rpk_hop_mtls_x509_wrong_purpose(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The X.509 fallback enforces certificate purpose, not just chain signatures.

    server.ocsp.pem chains cleanly to ca.ocsp.pem but carries extendedKeyUsage = serverAuth only, so
    it must not authenticate as a client. On BoringSSL, without X509_STORE_CTX_set_default(...,
    "ssl_client") the purpose check never runs and this connection is accepted.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory,
        "parent_mtls_purpose",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.pubkey.pem",
        client_cert_level=2,
        client_ca_file="ca.ocsp.pem",
    )
    edge = configure_edge(
        ats_factory,
        "edge_mtls_purpose",
        parent,
        "server.pubkey.pem",
        offer_client_x509=True,
        client_cert="server.ocsp.pem",
        client_key="server.ocsp.key",
    )
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a serverAuth-only cert must not authenticate as a client"
    # This chain verifies, so a generic failure would mean something else rejected it and the
    # purpose check went untested. BoringSSL and OpenSSL word X509_V_ERR_INVALID_PURPOSE differently.
    assert_log_contains(
        parent.traffic_out,
        "client certificate chain verification failed: (unsupported|unsuitable) certificate purpose",
        "the chain must be rejected on purpose alone, not on its signatures",
    )


def test_rpk_hop_outbound_x509_untrusted(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """ENFORCED rejects an origin chain that does not verify on the outbound X.509 fallback.

    The parent offers no raw public key, so the edge's custom_verify path takes its X.509 fallback,
    and the edge does not trust the parent's self-signed certificate.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_x509", origin, rpk_enabled=False)
    edge = configure_edge(ats_factory, "edge_fallback_untrusted", parent, "server.pubkey.pem", policy="ENFORCED")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "an origin chain that does not verify must not be served under ENFORCED"
    assert_log_contains(
        edge.diags_log,
        "Core server certificate verification failed.*Action=Terminate",
        "ENFORCED must terminate on the chain verdict itself",
    )


def test_rpk_hop_outbound_x509_trusted(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A verifiable origin chain is served under ENFORCED on the outbound X.509 fallback.

    This is the rolling upgrade case the feature exists to serve, with the chain verdict enforced.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_x509", origin, rpk_enabled=False)
    edge = configure_edge(
        ats_factory, "edge_fallback_enforced", parent, "server.pubkey.pem", policy="ENFORCED", server_ca_file="server.pem"
    )
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "a trusted origin chain must be served under ENFORCED during a rolling upgrade"
    assert_log_excludes(
        edge.traffic_out, "Origin authenticated with a raw public key", "this hop must fall back to X.509, not negotiate RPK"
    )


def test_rpk_hop_sni_client_ca_override(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The X.509 fallback honors a per-SNI client CA override where raw public keys are pinned.

    The verify_client action overrides the client CA on a connection that also pins raw public keys, so
    the fallback has to verify against the store that action installed rather than the one on the
    SSL_CTX. The global CA (server.pem) does not sign this client's certificate and the per-SNI
    override (signer.pem) does, so the connection only succeeds if the per-connection store is what
    the fallback used. Driven by curl rather than an edge, because an ATS hop toward an IP literal
    sends no SNI and so could never match the action. The failure paths that can leave the store
    stale need the context rebuild itself to fail and are not reachable from a test.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory,
        "parent_sni_ca",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.pubkey.pem",
        client_cert_level=2,
        client_ca_file="server.pem",
        sni_client_ca_file="signer.pem",
        sni_client_rpk_ca_file="server.pubkey.pem",
    )
    origin.start()
    parent.start()

    result = curl.run(
        f"-k --resolve 'random.server.com:{parent.https_port}:127.0.0.1'"
        f" --cert {SSL_DIRECTORY / 'signed-foo.pem'} --key {SSL_DIRECTORY / 'signed-foo.key'}"
        f" https://random.server.com:{parent.https_port}/",
        timeout=30,
    )
    assert result.returncode == 0, result.output
    stop_tiers(parent)

    assert "origin response" in result.output, "a client cert issued by the per-SNI CA override must authenticate"
    # The global CA cannot verify this chain, so reaching the origin proves the fallback used the
    # store the verify_client action installed. A missing store fails closed instead.
    assert_log_excludes(
        parent.diags_log, "no per-connection client CA store", "the per-connection store must be readable from the callback"
    )
    assert_log_excludes(parent.traffic_out, "client certificate chain verification failed", "the override must verify this chain")
    # The entry pins raw public keys too, so on BoringSSL the custom verify callback's fallback is
    # what verified the chain. OpenSSL has a single callback, so there is nothing to tell apart.
    if "BoringSSL" in ats_factory.tls_library():
        assert_log_contains(
            parent.traffic_out, "Callback: custom verify client cert", "the custom verify callback must verify this chain"
        )


@pytest.mark.parametrize("pin_source", ("sni.yaml", "records.yaml"))
@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
def test_rpk_hop_replaced_pin_set_retires_origin_sessions(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tls_version: str, pin_source: str
) -> None:
    """Replacing the edge's pinned set stops a cached origin session from being resumed.

    A resumed handshake never re-presents the key for the pin check to run again, so the cache key
    has to identify the set that authenticated the session.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param tls_version: TLS version of the hop between the edge and the parent.
    :param pin_source: Where the edge's pinned set is configured.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_pinning_edge(ats_factory, "edge_resume", parent, pin_source)
    edge.records.update(
        {
            # A connection per request, so that each one offers the cached session.
            "proxy.config.http.server_session_sharing.match": "none",
            "proxy.config.ssl.origin_session_cache.enabled": 1,
        }
    )
    limit_hop_tls_version(edge, tls_version)
    start_hop(origin, parent, edge)

    for _ in range(2):
        assert "origin response" in request_through(curl, edge).output
    # Without a resumption here there would be nothing for the replacement to retire.
    content = wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 1)
    assert content.count(NEW_ORIGIN_SESSION) == 1, content

    rewrite_watched_file(edge.ssl_directory / "server.pubkey.pem", WIDENED_PIN_SET)
    statuses = reload_config(edge, "replace-pin-set")
    assert PIN_RELOAD_TASK[pin_source] in statuses, statuses

    assert "origin response" in request_through(curl, edge).output
    content = wait_for_file_lines(edge.traffic_out, NEW_ORIGIN_SESSION, 2)
    assert content.count(REUSED_ORIGIN_SESSION) == 1, content
    # The reload also rebuilds the edge's client SSL_CTX, so the key usually changes through the
    # context address alone and the full handshake above would follow even without the digest. The
    # digest is still needed because a new context can reuse the old one's address, and this
    # comparison is what fails when it goes missing.
    keys = origin_session_lookup_keys(edge.traffic_out, 3)
    digests = [key.rsplit(":", 1)[-1] for key in keys]
    assert digests[0] == digests[1] != digests[2], keys


@pytest.mark.parametrize("pin_source", ("sni.yaml", "records.yaml"))
@pytest.mark.parametrize("match", ("both", "host"))
def test_rpk_hop_replaced_pin_set_retires_pooled_connections(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, match: str, pin_source: str
) -> None:
    """A pooled origin connection is reused only while the edge still pins the key that authenticated it.

    The edge reaches the parent by an IP literal and so sends no SNI, which a name comparison would
    find equal on both sides whatever the pinned set.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param match: proxy.config.http.server_session_sharing.match. The session pool searches by
        address for "both" and by hostname alone for "host", and either way the pool checks the
        presented key, not a name.
    :param pin_source: Where the edge's pinned set is configured.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_pinning_edge(ats_factory, "edge_pool", parent, pin_source)
    # The pool is per thread, so one thread keeps every request in reach of the pooled connection.
    edge.records.update(
        {
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.http.server_session_sharing.match": match,
        }
    )
    start_hop(origin, parent, edge)
    pin_file = edge.ssl_directory / "server.pubkey.pem"

    for _ in range(2):
        assert "origin response" in request_through(curl, edge).output
    # Without reuse here there would be no pooled connection for the replacement to retire.
    assert inbound_handshakes(parent) == 1, "the second request should reuse the pooled connection"

    rewrite_watched_file(pin_file, pin_file.read_text())
    statuses = reload_config(edge, "unchanged-pin-set")
    assert PIN_RELOAD_TASK[pin_source] in statuses, statuses
    assert "origin response" in request_through(curl, edge).output
    assert inbound_handshakes(parent) == 1, "an unchanged pinned set should keep its pooled connection"

    # Adding a key for rotation leaves the one that authenticated the connection trusted.
    rewrite_watched_file(pin_file, WIDENED_PIN_SET)
    statuses = reload_config(edge, "rotate-pin-set")
    assert PIN_RELOAD_TASK[pin_source] in statuses, statuses
    assert "origin response" in request_through(curl, edge).output
    assert inbound_handshakes(parent) == 1, "a set that still trusts the key should keep its pooled connection"

    rewrite_watched_file(pin_file, (SSL_DIRECTORY / "server.wrongpubkey.pem").read_text())
    statuses = reload_config(edge, "replace-pin-set")
    assert PIN_RELOAD_TASK[pin_source] in statuses, statuses
    assert "origin response" not in request_through(curl, edge).output, (
        "a request whose set no longer trusts the key must not reuse the connection that key authenticated"
    )
    stop_tiers(edge, parent)
    assert_log_contains(
        edge.diags_log,
        "Origin raw public key did not match any trusted key. Action=Terminate",
        "the request must be refused by a new handshake against the replaced set",
    )


@pytest.mark.parametrize("policy", ("PERMISSIVE", "DISABLED"))
@pytest.mark.parametrize("origin_alpn", ("http/1.1", "h2,http/1.1"), ids=("http1", "h2"))
def test_rpk_hop_unpinned_connection_not_reused_when_enforced(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, origin_alpn: str, policy: str
) -> None:
    """A connection whose key was never matched against the pin set does not carry an ENFORCED request.

    Under PERMISSIVE the key was compared and accepted despite the mismatch; under DISABLED it was
    never compared. The pinned set is the same for every request, so only the key that connection
    presented and the requesting transaction's policy tell them apart. Over HTTP/2 the first request
    takes the session through the connection handoff and the pooled session is multiplexed; each goes
    through a separate check.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param origin_alpn: Protocols the edge offers toward the parent.
    :param policy: The edge's own verification policy toward the parent.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_policy",
        parent,
        "server.wrongpubkey.pem",
        policy=policy,
        extra_remap_rules=[
            f"map /enforced/ https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
            " @pparam=proxy.config.ssl.client.verify.server.policy=ENFORCED"
        ],
    )
    edge.records.update(
        {
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.ssl.client.alpn_protocols": origin_alpn,
        }
    )
    start_hop(origin, parent, edge)

    # A request under the edge's own policy would accept the key in a new handshake, so it may use the
    # connection.
    for _ in range(2):
        assert "origin response" in request_through(curl, edge).output, f"{policy} should accept the unpinned key"
    assert inbound_handshakes(parent) == 1, f"the second {policy} request should reuse the connection"
    # PERMISSIVE compared the key once, in the one handshake; DISABLED never compared it.
    mismatches_before = 1 if policy == "PERMISSIVE" else 0
    if mismatches_before:
        wait_for_file_lines(edge.traffic_out, PIN_MISMATCH, mismatches_before)
    assert len(re.findall(PIN_MISMATCH, edge.traffic_out.read_text(errors="replace"))) == mismatches_before
    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
    assert result.returncode == 0, result.output
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "an ENFORCED request must not reuse a connection its pin set never matched"
    # Counted rather than read from the warnings, which are throttled.
    assert len(re.findall(PIN_MISMATCH, edge.traffic_out.read_text(errors="replace"))) > mismatches_before, (
        "the ENFORCED request must be refused by a handshake of its own"
    )


@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
def test_rpk_hop_mtls_replaced_pin_set_retires_sessions(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, tls_version: str
) -> None:
    """Replacing a parent's trusted client keys stops a session they authenticated from being resumed.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param tls_version: TLS version of the hop between the edge and the parent.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory, "parent_mtls", origin, rpk_enabled=True, client_rpk_ca_file="server.pubkey.pem", client_cert_level=2
    )
    edge = configure_edge(ats_factory, "edge_mtls", parent, "server.pubkey.pem", offer_client_rpk=True)
    edge.records.update(
        {
            # A connection per request, so that each one offers the cached session.
            "proxy.config.http.server_session_sharing.match": "none",
            "proxy.config.ssl.origin_session_cache.enabled": 1,
        }
    )
    limit_hop_tls_version(edge, tls_version)
    start_hop(origin, parent, edge)
    pin_file = parent.ssl_directory / "server.pubkey.pem"

    for _ in range(2):
        assert "origin response" in request_through(curl, edge).output
    # Without a resumption here there would be nothing for the replacement to retire.
    content = wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 1)
    assert content.count(NEW_ORIGIN_SESSION) == 1, content

    # The identity is derived from the keys, so a reload that leaves them unchanged keeps resuming.
    rewrite_watched_file(pin_file, pin_file.read_text())
    statuses = reload_config(parent, "unchanged-pin-set")
    assert "SSLConfig" in statuses, statuses
    assert "origin response" in request_through(curl, edge).output
    content = wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 2)
    assert content.count(NEW_ORIGIN_SESSION) == 1, content

    rewrite_watched_file(pin_file, WIDENED_PIN_SET)
    statuses = reload_config(parent, "replace-pin-set")
    assert "SSLConfig" in statuses, statuses
    assert "origin response" in request_through(curl, edge).output
    content = wait_for_file_lines(edge.traffic_out, NEW_ORIGIN_SESSION, 2)
    assert content.count(REUSED_ORIGIN_SESSION) == 2, content


def test_rpk_hop_sni_client_ca_on_selected_entry(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A verify_client CA override still applies on an entry selected by SNI in a raw public key deployment.

    With raw public keys configured, OpenSSL switches to the selected entry's context while reading
    the ClientHello, which replaces the certificate state a verify_client action had already set up.
    The action's CA must still be the one client certificates are verified against afterwards.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = ats_factory.create("parent_selected", enable_tls=True, enable_cache=False)
    parent.copy_to_ssl(
        SSL_DIRECTORY / "server.pem",
        SSL_DIRECTORY / "server.key",
        SSL_DIRECTORY / "server-foo.pem",
        SSL_DIRECTORY / "server-foo.key",
        SSL_DIRECTORY / "signer.pem",
        SSL_DIRECTORY / "aaa-ca.pem",
    )
    parent.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}")
    # The default entry's raw public key setting is what makes this a raw public key deployment; the
    # entry under test, selected by its name foo.com, has none of its own.
    parent.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                dict(DEFAULT_MULTICERT_ENTRY, ssl_rpk_enabled=1),
                {"ssl_cert_name": "server-foo.pem", "ssl_key_name": "server-foo.key"},
            ]
        }
    )
    parent.write_config_file(
        "sni.yaml",
        f"sni:\n- fqdn: foo.com\n  verify_client: STRICT\n  verify_client_ca_certs: {parent.ssl_directory / 'aaa-ca.pem'}\n",
    )
    parent.records.update(
        {
            "proxy.config.ssl.CA.cert.path": str(parent.ssl_directory),
            "proxy.config.ssl.CA.cert.filename": "signer.pem",
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "ssl_verify|ssl_load",
        }
    )
    origin.start()
    parent.start()

    def request(client_cert: str) -> CommandResult:
        """Send one request for foo.com presenting a client certificate.

        :param client_cert: Base name of the client certificate and key under ssl/.
        """

        return curl.run(
            f"-k --resolve 'foo.com:{parent.https_port}:127.0.0.1'"
            f" --cert {SSL_DIRECTORY / (client_cert + '.pem')} --key {SSL_DIRECTORY / (client_cert + '.key')}"
            f" https://foo.com:{parent.https_port}/",
            timeout=30,
        )

    # The positive control: rejecting both certificates would also satisfy the check below.
    assert "origin response" in request("aaa-signed").output, "a certificate from the verify_client CA must authenticate"
    assert "origin response" not in request("signed-bar").output, "a certificate only the global CA trusts must not authenticate"
    stop_tiers(parent)


def test_rpk_hop_outbound_x509_wrong_purpose(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The outbound X.509 fallback enforces certificate purpose, not just chain signatures.

    responder.ocsp.pem chains to ca.ocsp.pem, which the edge trusts, but carries extendedKeyUsage =
    OCSPSigning only, so it must not authenticate the next hop. On BoringSSL, without
    X509_STORE_CTX_set_default(..., "ssl_server") the purpose check never runs and it is accepted.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory, "parent_purpose", origin, rpk_enabled=False, server_cert="responder.ocsp.pem", server_key="responder.ocsp.key"
    )
    edge = configure_edge(ats_factory, "edge_purpose", parent, "server.pubkey.pem", server_ca_file="ca.ocsp.pem")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a certificate not issued for server authentication must not be served"
    # BoringSSL and OpenSSL word X509_V_ERR_INVALID_PURPOSE differently.
    assert_log_contains(
        edge.diags_log,
        "Core server certificate verification failed.*Action=Terminate Error=(unsupported|unsuitable) certificate purpose",
        "the chain must be rejected on purpose alone, not on its signatures",
    )


def test_rpk_hop_outbound_x509_name_mismatch(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The outbound X.509 fallback checks the name when verify_server_properties asks for it.

    The edge reaches the parent by an IP literal, which is not in server.pem, so with ALL a trusted
    chain still fails on its name.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_name", origin, rpk_enabled=False)
    edge = configure_edge(ats_factory, "edge_name", parent, "server.pubkey.pem", server_ca_file="server.pem", properties="ALL")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a certificate that does not name the next hop must not be served"
    assert_log_contains(
        edge.diags_log, r"SNI \(127\.0\.0\.1\) not in certificate\. Action=Terminate", "the chain must be rejected on its name"
    )


def test_rpk_hop_verify_server_hook_rejects_pinned_key(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """TS_EVENT_SSL_VERIFY_SERVER runs for a raw public key and can reject one that matched its pin.

    ssl_verify_test fails every connection that sends no SNI, as one toward an IP literal does.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_hook", parent, "server.pubkey.pem", plugin="ssl_verify_test.so -count=1")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a plugin rejection must stop the request"
    assert_log_contains(
        edge.traffic_out,
        "Origin authenticated with a raw public key .*pin match=yes",
        "the pin must have matched, so that only the plugin rejected it",
    )
    assert_log_contains(
        edge.diags_log,
        "TS_EVENT_SSL_VERIFY_SERVER plugin failed the origin raw public key check",
        "the verify hook must run for a raw public key",
    )


def test_rpk_hop_verify_client_hook_rejects_pinned_key(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """TS_EVENT_SSL_VERIFY_CLIENT runs for a raw public key and can reject one that matched its pin.

    ssl_client_verify_test fails a connection with no certificate to check, which is what a raw
    public key presents to it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory,
        "parent_hook",
        origin,
        rpk_enabled=True,
        client_rpk_ca_file="server.pubkey.pem",
        client_cert_level=2,
        plugin="ssl_client_verify_test.so -count=1 -good=random.server.com",
    )
    edge = configure_edge(ats_factory, "edge_mtls", parent, "server.pubkey.pem", offer_client_rpk=True)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" not in result.output, "a plugin rejection must stop the request"
    assert_log_contains(
        parent.traffic_out,
        "Client authenticated with a raw public key .*pin match=yes",
        "the pin must have matched, so that only the plugin rejected it",
    )
    assert_log_contains(
        parent.diags_log,
        "TS_EVENT_SSL_VERIFY_CLIENT plugin failed the client raw public key check",
        "the verify hook must run for a raw public key",
    )


def test_rpk_hop_mtls_unpinned_parent_takes_x509(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A parent that trusts no client raw public keys does not negotiate one, though it offers its own server key.

    The edge offers its raw public key and falls back to its X.509 client certificate, which the
    parent verifies.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(
        ats_factory, "parent_unpinned", origin, rpk_enabled=True, client_cert_level=2, client_ca_file="server.pem"
    )
    edge = configure_edge(ats_factory, "edge_unpinned", parent, None, offer_client_rpk=True, server_ca_file="server.pem")
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the edge's X.509 client certificate should authenticate"
    assert_log_excludes(
        parent.traffic_out, "Client authenticated with a raw public key", "the parent must not negotiate a raw public key"
    )


def test_rpk_hop_offer_without_client_key(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """client_rpk_enabled without a client certificate or key does not fail the connection.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_nokey", parent, "server.pubkey.pem", offer_client_rpk_without_key=True)
    start_hop(origin, parent, edge)

    result = request_through(curl, edge)
    stop_tiers(edge, parent)

    assert "origin response" in result.output, "the connection should proceed without offering a raw public key"
    assert_log_contains(
        edge.diags_log,
        "client_rpk_enabled has no effect without a client certificate/key",
        "the operator should be told the setting did nothing",
    )


def test_rpk_hop_resumed_connection_is_reused(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A pooled connection that resumed a cached session is reused like one from a full handshake.

    A resumed handshake runs no verify callback, so the key that reuse is checked against has to
    come from the session instead.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(ats_factory, "edge_resumed_pool", parent, "server.pubkey.pem")
    edge.records.update(
        {
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.ssl.origin_session_cache.enabled": 1,
            # Short enough that the first connection leaves the pool, and the next one resumes its
            # session, within the test.
            "proxy.config.http.keep_alive_no_activity_timeout_out": 2,
        }
    )
    start_hop(origin, parent, edge)

    assert "origin response" in request_through(curl, edge).output
    wait_for_metric(edge, "proxy.process.http.current_server_connections", 0)
    assert "origin response" in request_through(curl, edge).output
    wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 1)
    assert "origin response" in request_through(curl, edge).output
    assert inbound_handshakes(parent) == 2, "the connection that resumed a session should be reused from the pool"


def test_rpk_hop_resumed_disabled_connection_not_reused_when_enforced(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl
) -> None:
    """A connection that resumed a session under DISABLED does not carry an ENFORCED request.

    A full handshake under DISABLED never compares the key, so it records none; a resumed one must not
    record the key the session carries either. The pinned key is the parent's own, so the ENFORCED
    request's own handshake succeeds and only the parent's handshake count shows whether it reused
    the connection.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_edge(
        ats_factory,
        "edge_resumed_disabled",
        parent,
        "server.pubkey.pem",
        policy="DISABLED",
        extra_remap_rules=[
            f"map /enforced/ https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
            " @pparam=proxy.config.ssl.client.verify.server.policy=ENFORCED",
            # The connection a request releases takes that request's idle timeout, so only the first
            # connection leaves the pool quickly. The one that resumes its session keeps the default,
            # so it cannot time out of the pool and pass for a refusal within the test.
            f"map /short-idle/ https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
            " @pparam=proxy.config.http.keep_alive_no_activity_timeout_out=2",
        ],
    )
    edge.records.update(
        {
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.ssl.origin_session_cache.enabled": 1,
        }
    )
    start_hop(origin, parent, edge)

    first = curl.run(f"-k https://127.0.0.1:{edge.https_port}/short-idle/", timeout=30)
    assert first.returncode == 0, first.output
    assert "origin response" in first.output
    wait_for_metric(edge, "proxy.process.http.current_server_connections", 0)
    assert "origin response" in request_through(curl, edge).output
    wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 1)
    assert "origin response" in request_through(curl, edge).output
    assert inbound_handshakes(parent) == 2, "a DISABLED request should reuse the connection that resumed"
    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
    assert result.returncode == 0, result.output
    assert "origin response" in result.output, "the ENFORCED request should succeed over a connection of its own"
    assert inbound_handshakes(parent) == 3, "the ENFORCED request must not reuse the connection that resumed under DISABLED"


def configure_permissive_edge(
    ats_factory: ATSFactory,
    name: str,
    parent: ATS,
    pin_file: str,
    *,
    plugin: str | None = None,
    tls_version: str = "1.3",
    pin_source: str = "sni.yaml",
    origin_alpn: str = "http/1.1",
) -> ATS:
    """Configure an edge whose own policy is PERMISSIVE, with a rule that verifies under ENFORCED.

    One thread keeps every request in reach of the pooled connection, and the origin session cache
    lets a later connection resume the session of an earlier one.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param name: Unique ATS name within the test.
    :param parent: Parent the edge forwards to.
    :param pin_file: Trusted parent raw public keys.
    :param plugin: plugin.config line for a test plugin to load, or None.
    :param tls_version: The TLS version the hop to the parent is held to.
    :param pin_source: "sni.yaml" to pin pin_file with verify_server_rpk_ca, or "records.yaml" to pin
        it with proxy.config.ssl.client.CA.rpk.filename.
    :param origin_alpn: Protocols the edge offers toward the parent.
    """

    edge = configure_edge(
        ats_factory,
        name,
        parent,
        pin_file if pin_source == "sni.yaml" else None,
        global_pin_file=pin_file if pin_source == "records.yaml" else None,
        policy="PERMISSIVE",
        plugin=plugin,
        extra_remap_rules=[
            f"map /enforced/ https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
            " @pparam=proxy.config.ssl.client.verify.server.policy=ENFORCED",
            # The connection a request releases takes that request's idle timeout, so only the first
            # connection leaves the pool quickly, and the one that resumes its session stays.
            f"map /short-idle/ https://127.0.0.1:{parent.https_port}/ @plugin=conf_remap.so"
            " @pparam=proxy.config.http.keep_alive_no_activity_timeout_out=2",
        ],
    )
    edge.records.update(
        {
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.ssl.origin_session_cache.enabled": 1,
            "proxy.config.ssl.client.alpn_protocols": origin_alpn,
        }
    )
    limit_hop_tls_version(edge, tls_version)
    return edge


def pool_permissive_connection(curl: Curl, edge: ATS, handshake: str) -> None:
    """Leave a connection opened under PERMISSIVE in the edge's pool, and show that it is reused.

    :param curl: Curl command runner.
    :param edge: Edge configured by configure_permissive_edge().
    :param handshake: "full", or "resumed" for a pooled connection that resumed the session of an
        earlier one, which runs no verify callback.
    """

    if handshake == "resumed":
        first = curl.run(f"-k https://127.0.0.1:{edge.https_port}/short-idle/", timeout=30)
        assert first.returncode == 0, first.output
        assert "origin response" in first.output, "PERMISSIVE should accept the key"
        wait_for_metric(edge, "proxy.process.http.current_server_connections", 0)
    assert "origin response" in request_through(curl, edge).output, "PERMISSIVE should accept the key"
    if handshake == "resumed":
        wait_for_file_lines(edge.traffic_out, REUSED_ORIGIN_SESSION, 1)
    reuses_before = origin_reuses(edge)
    assert "origin response" in request_through(curl, edge).output
    assert origin_reuses(edge) == reuses_before + 1, "a PERMISSIVE request should reuse the pooled connection"


# The warning a PERMISSIVE handshake logs when it continues past each failed check.
WARNED_FAILURE = {
    "weak_key": r"Origin raw public key failed verification\. Action=Continue",
    "hook_rejection": r"TS_EVENT_SSL_VERIFY_SERVER plugin failed the origin raw public key check .* Action=Continue",
}


def configure_checked_hop(
    ats_factory: ATSFactory, services: ServiceFactory, failure: str, *, tls_version: str = "1.3", origin_alpn: str
) -> tuple[OriginServer, ATS, ATS]:
    """Configure a hop whose edge, under PERMISSIVE, pins the parent's key and sees one check fail, or none.

    Skips weak_key where the TLS library has no security level.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param failure: "weak_key" for a key below the edge's security level, which OpenSSL reports before
        the pin decision; "hook_rejection" for ssl_verify_test, which rejects every connection that sends
        no SNI, as one toward an IP literal does; or "none".
    :param tls_version: The TLS version the hop to the parent is held to.
    :param origin_alpn: Protocols the edge offers toward the parent.
    :return: The origin, parent and edge, not yet started.
    """

    if failure == "weak_key" and "BoringSSL" in ats_factory.tls_library():
        pytest.skip("BoringSSL has no security level to hold the key below")

    origin = configure_origin(services)
    if failure == "weak_key":
        # server-foo.pem has a 2048-bit RSA key, which security level 3 refuses.
        parent = configure_parent(
            ats_factory, "parent_rpk", origin, rpk_enabled=True, server_cert="server-foo.pem", server_key="server-foo.key"
        )
        edge = configure_permissive_edge(
            ats_factory, "edge_weak_key", parent, "server-foo.pubkey.pem", tls_version=tls_version, origin_alpn=origin_alpn
        )
        edge.copy_to_ssl(SSL_DIRECTORY / "server-foo.pubkey.pem")
        edge.records.update({"proxy.config.ssl.client.cipher_suite": "DEFAULT:@SECLEVEL=3"})
    else:
        parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
        edge = configure_permissive_edge(
            ats_factory,
            "edge_hook_rejection" if failure == "hook_rejection" else "edge_clean",
            parent,
            "server.pubkey.pem",
            plugin="ssl_verify_test.so -count=1" if failure == "hook_rejection" else None,
            tls_version=tls_version,
            origin_alpn=origin_alpn,
        )
    return origin, parent, edge


@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
@POOLED_CONNECTION
@pytest.mark.parametrize("failure", ("weak_key", "hook_rejection"))
def test_rpk_hop_warned_connection_not_reused_when_enforced(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    curl: Curl,
    failure: str,
    handshake: str,
    origin_alpn: str,
    tls_version: str,
) -> None:
    """A connection PERMISSIVE carried past a failed check other than the pin does not carry an ENFORCED request.

    The key is in the pinned set either way. For weak_key it is below the edge's security level, which
    OpenSSL reports before the pin decision; for hook_rejection, ssl_verify_test rejects every
    connection that sends no SNI, as one toward an IP literal does. A new ENFORCED handshake refuses
    the key in both cases, so the ENFORCED request must open a connection of its own and be refused.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param failure: The check that fails.
    :param handshake: Whether the pooled connection came from a full handshake or a resumed one.
    :param origin_alpn: Protocols the edge offers toward the parent.
    :param tls_version: The TLS version the hop to the parent is held to.
    """

    origin, parent, edge = configure_checked_hop(ats_factory, services, failure, tls_version=tls_version, origin_alpn=origin_alpn)
    if failure == "weak_key" and handshake == "resumed" and tls_version == "1.2":
        pytest.skip("security level 3 disables TLS 1.2 session tickets, and the parent resumes no session by its ID")
    warning = WARNED_FAILURE[failure]
    start_hop(origin, parent, edge)

    pool_permissive_connection(curl, edge, handshake)
    assert_hop_protocol(parent, origin_alpn)
    reuses_before = origin_reuses(edge)
    errors_before = tls_errors(edge)
    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
    assert result.returncode == 0, result.output
    reuses_after = origin_reuses(edge)
    errors_after = tls_errors(edge)
    stop_tiers(edge, parent)

    assert_log_contains(edge.diags_log, warning, "the PERMISSIVE handshake must have continued past the failed check")
    assert reuses_after == reuses_before, "an ENFORCED request must not reuse a connection that failed a check"
    assert "origin response" not in result.output, "the ENFORCED request must not be served"
    # Counted rather than read from the Terminate warning, which for a weak key is throttled after the Continue one.
    assert errors_after > errors_before, "the ENFORCED request's own handshake must refuse the key"


@pytest.mark.parametrize("pin_source", ("sni.yaml", "records.yaml"))
@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
@POOLED_CONNECTION
def test_rpk_hop_mismatched_connection_not_reused_after_key_added(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    curl: Curl,
    handshake: str,
    origin_alpn: str,
    tls_version: str,
    pin_source: str,
) -> None:
    """Adding a key to the pinned set does not let an ENFORCED request reuse a connection that key failed.

    The connection was accepted under PERMISSIVE although its key was outside the set. After a reload
    adds the key, a new ENFORCED handshake accepts it, so the ENFORCED request must be served over a
    connection of its own rather than the one that failed.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param handshake: Whether the pooled connection came from a full handshake or a resumed one.
    :param origin_alpn: Protocols the edge offers toward the parent.
    :param tls_version: The TLS version the hop to the parent is held to.
    :param pin_source: Where the edge's pinned set is configured.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_permissive_edge(
        ats_factory,
        "edge_key_added",
        parent,
        "server.wrongpubkey.pem",
        tls_version=tls_version,
        pin_source=pin_source,
        origin_alpn=origin_alpn,
    )
    start_hop(origin, parent, edge)
    pin_file = edge.ssl_directory / "server.wrongpubkey.pem"

    pool_permissive_connection(curl, edge, handshake)
    assert_hop_protocol(parent, origin_alpn)
    wait_for_file_lines(edge.traffic_out, PIN_MISMATCH, 1)
    rewrite_watched_file(pin_file, WIDENED_PIN_SET)
    statuses = reload_config(edge, "add-key")
    assert PIN_RELOAD_TASK[pin_source] in statuses, statuses
    # Without the connection still pooled after the reload, the ENFORCED request would open its own anyway.
    reuses_before = origin_reuses(edge)
    assert "origin response" in request_through(curl, edge).output
    assert origin_reuses(edge) == reuses_before + 1, "the reload should leave the connection in the pool"
    reuses_before = origin_reuses(edge)
    handshakes_before = inbound_handshakes(parent)
    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
    assert result.returncode == 0, result.output

    assert "origin response" in result.output, "the ENFORCED request should be served once its set trusts the key"
    assert origin_reuses(edge) == reuses_before, "an ENFORCED request must not reuse a connection whose key failed the pin"
    assert inbound_handshakes(parent) == handshakes_before + 1, "the ENFORCED request should open a connection of its own"


@pytest.mark.parametrize("tls_version", ("1.3", "1.2"))
@POOLED_CONNECTION
def test_rpk_hop_clean_permissive_connection_reused_when_enforced(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, handshake: str, origin_alpn: str, tls_version: str
) -> None:
    """A connection opened under PERMISSIVE that passed every check carries an ENFORCED request.

    Its key is in the pinned set and nothing failed, so a new ENFORCED handshake would accept it too.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param handshake: Whether the pooled connection came from a full handshake or a resumed one.
    :param origin_alpn: Protocols the edge offers toward the parent.
    :param tls_version: The TLS version the hop to the parent is held to.
    """

    origin = configure_origin(services)
    parent = configure_parent(ats_factory, "parent_rpk", origin, rpk_enabled=True)
    edge = configure_permissive_edge(
        ats_factory, "edge_clean", parent, "server.pubkey.pem", tls_version=tls_version, origin_alpn=origin_alpn
    )
    start_hop(origin, parent, edge)

    pool_permissive_connection(curl, edge, handshake)
    assert_hop_protocol(parent, origin_alpn)
    reuses_before = origin_reuses(edge)
    result = curl.run(f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
    assert result.returncode == 0, result.output

    assert "origin response" in result.output, "the ENFORCED request should be served"
    assert origin_reuses(edge) == reuses_before + 1, "the ENFORCED request should reuse the connection that passed every check"


@pytest.mark.parametrize("failure", ("none", "weak_key", "hook_rejection"))
def test_rpk_hop_waiting_enforced_shares_connection_only_if_clean(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, failure: str
) -> None:
    """An ENFORCED request waiting for the connection a PERMISSIVE request opens shares it only if every check passed.

    Both requests wait for the same new connection, and when it opens each is checked before it may
    share the session. Where a check failed, the ENFORCED request must open a connection of its own,
    which refuses the key; where none failed, it shares the session. Only a multiplexed session is
    shared with waiting requests, so this runs over HTTP/2. A waiting request shares a new connection,
    which is a full handshake whatever the TLS version, so this runs over TLS 1.3 only.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Curl command runner.
    :param failure: The check that fails, or "none".
    """

    origin_alpn = "h2,http/1.1"
    origin, parent, edge = configure_checked_hop(ats_factory, services, failure, origin_alpn=origin_alpn)
    edge.records.update({"proxy.config.diags.debug.tags": "ssl_verify|http_connect|http_ss"})
    start_hop(origin, parent, edge)
    errors_before = tls_errors(edge)

    with ThreadPoolExecutor(max_workers=2) as executor:
        # The stopped parent holds the PERMISSIVE request's connection in its handshake until both
        # requests wait for it.
        parent.send_signal(signal.SIGSTOP)
        try:
            permissive = executor.submit(request_through, curl, edge)
            wait_for_file_lines(edge.traffic_out, r"Queue multiplexed request", 1)
            enforced_request = executor.submit(curl.run, f"-k https://127.0.0.1:{edge.https_port}/enforced/", timeout=30)
            wait_for_file_lines(edge.traffic_out, r"Add entry to connection queue\. size=2", 1)
        finally:
            parent.send_signal(signal.SIGCONT)
        permissive_result = permissive.result()
        enforced = enforced_request.result()
    assert enforced.returncode == 0, enforced.output
    errors_after = tls_errors(edge)
    handshakes = inbound_handshakes(parent)
    assert_hop_protocol(parent, origin_alpn)
    stop_tiers(edge, parent)
    log = edge.traffic_out.read_text(errors="replace")

    assert "origin response" in permissive_result.output, "PERMISSIVE should accept the key"
    if failure == "none":
        assert "origin response" in enforced.output, "the ENFORCED request should be served"
        assert "CONNECT_EVENT_DIRECT" not in log, "the ENFORCED request should share the connection that passed every check"
        assert log.count("Pass along CONNECT_EVENT_TXN") == 2, "both requests should share the session"
        assert handshakes == 1, "both requests should have used the one connection"
        return
    assert_log_contains(
        edge.diags_log, WARNED_FAILURE[failure], "the PERMISSIVE handshake must have continued past the failed check"
    )
    assert "Pass along CONNECT_EVENT_DIRECT" in log, "the ENFORCED request must be sent to open a connection of its own"
    assert log.count("Pass along CONNECT_EVENT_TXN") == 1, "the PERMISSIVE request should be handed the session"
    assert "origin response" not in enforced.output, "the ENFORCED request must not be served"
    assert errors_after > errors_before, "the ENFORCED request's own handshake must refuse the key"
