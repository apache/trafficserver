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
"""Inbound Encrypted Client Hello: decryption, rejection, rotation, refused tunnels and metrics."""

import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

import pytest
from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory, wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent
SSL_DIRECTORY = TEST_DIRECTORY / "ssl"
INNER_CLIENT = TEST_DIRECTORY / "tls_ech_inner_client.py"

# The key files were generated with OpenSSL 4's `openssl ech -public_name <name>`. ech-current.pem
# and ech-previous.pem are loaded; ech-unknown.pem is a key ATS never holds, standing in for a stale
# DNS record. These three have the public name bar.com. ech-no-key.pem is ech-current.pem's ECHCONFIG
# block alone. ech-public-ec.pem has the public name foo.com and ech-public-uncovered.pem has
# uncovered.example.
PUBLIC_NAME = "bar.com"
INNER_NAME = "foo.com"
TUNNEL_NAME = "tunnel.foo.com"

# RFC 8446 alert description.
ILLEGAL_PARAMETER = 47

# Logged when a reload changes the keys an OpenSSL QUIC listener cannot pick up.
QUIC_KEYS_WARNING = "OpenSSL QUIC listeners keep the keys they started with"


def config_list(name: str) -> str:
    """Return the base64 ECHConfigList of a key file, as it would be published in DNS.

    :param name: Key file name under the ssl directory.
    """

    text = (SSL_DIRECTORY / name).read_text()
    match = re.search(r"-----BEGIN ECHCONFIG-----\n(.*?)-----END ECHCONFIG-----", text, re.DOTALL)
    assert match is not None, name
    return "".join(match.group(1).split())


def curl_has_ech() -> bool:
    """Return whether the installed curl supports ECH through a TLS backend that reports retry configs.

    Only curl's OpenSSL backend, which also serves BoringSSL, prints them.
    """

    output = subprocess.run(("curl", "--version"), capture_output=True, text=True, check=False).stdout
    lines = output.splitlines()
    version = next((line for line in lines if line.startswith("curl ")), "")
    features = next((line for line in lines if line.startswith("Features:")), "")
    # The backend is listed as name/version, or as the bare name when curl knows no version.
    backend = any(token.split("/")[0] in ("OpenSSL", "BoringSSL") for token in version.split())
    return backend and "ECH" in features.split()


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the HTTP origin behind the remap rule.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("server")
    for path in (
        "/current",
        "/previous",
        "/unknown",
        "/grease",
        "/plain",
        "/after-failed-reload",
        "/rotated",
        "/h3",
        "/delayed",
        "/delayed-h3",
        "/before",
        "/updated",
        "/failed-update",
    ):
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: {INNER_NAME}\r\n\r\n"},
            {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\n", "body": "ok"},
        )
    return origin


def configure_tunnel_origin(services: ServiceFactory) -> OriginServer:
    """Create the TLS origin a blind tunnel would forward to.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("tunnel-server", ssl=True)
    origin.add_response(
        {"headers": f"GET / HTTP/1.1\r\nHost: {TUNNEL_NAME}\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 9\r\n\r\n", "body": "tunneled!"},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer, _tunnel_origin: OriginServer, enable_quic: bool) -> ATS:
    """Configure certificates for the inner and public names, the ECH keys, a tunnel and SNI logging.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param _origin: Test-local origin behind the remap rule.
    :param _tunnel_origin: Test-local TLS origin behind the tunnel route.
    :param enable_quic: Whether to open a QUIC listener as well.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_quic=enable_quic, enable_cache=False)
    ats.set_startup_timeout(60)
    ats.copy_to_ssl(
        SSL_DIRECTORY / "signed-foo.pem",
        SSL_DIRECTORY / "signed-foo.key",
        SSL_DIRECTORY / "signed-bar.pem",
        SSL_DIRECTORY / "signed-bar.key",
        SSL_DIRECTORY / "ech-current.pem",
        SSL_DIRECTORY / "ech-previous.pem",
        SSL_DIRECTORY / "ech-no-key.pem",
    )
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {"ssl_cert_name": "signed-foo.pem", "ssl_key_name": "signed-foo.key"},
                {"ssl_cert_name": "signed-bar.pem", "ssl_key_name": "signed-bar.key", "dest_ip": "*"},
            ]
        }
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.ech.filename": "ech-current.pem ech-previous.pem",
            # A partial reload commits whatever loaded, so the failed reload below checks that a lookup
            # whose ECH keys failed to load is still not committed.
            "proxy.config.ssl.server.multicert.partial_reload": 1,
            "proxy.config.http.connect_ports": f"{_tunnel_origin.https_port}",
            "proxy.config.quic.server.stateless_retry_enabled": 0,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|ssl|ssl-diag|ssl_ech|quic",
        }
    )
    ats.allow_private_connect(methods=("CONNECT", "GET"))
    # From the reload with a key file that has no private key, which the test makes fail on purpose.
    ats.allow_errors(r"ECH key file .*ech-no-key\.pem: no PRIVATE KEY")
    ats.allow_errors(r"\((ssl|quic)\) .*ssl_multicert\.yaml failed to load")
    ats.write_config_file("sni.yaml", f"sni:\n  - fqdn: {TUNNEL_NAME}\n    tunnel_route: 127.0.0.1:{_tunnel_origin.https_port}\n")
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}")
    ats.set_logging_yaml(
        {
            "logging": {
                "formats": [{"name": "ech_access", "format": "sni=%<cssn> path=%<cqup> status=%<pssc>"}],
                "logs": [{"filename": "ech_access", "format": "ech_access"}],
            }
        }
    )
    return ats


def request(
    path: str,
    ech: tuple[str, ...],
    *,
    _ats: ATS,
    _curl: Curl,
    host: str = INNER_NAME,
    http3: bool = False,
):
    """Send one HTTPS request to host with the given --ech settings and return curl's result.

    :param path: Request path, which also names the case in the access log.
    :param ech: Values for repeated --ech options; empty for a client without ECH.
    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    :param host: Name the client connects to, which ECH carries in the inner ClientHello.
    :param http3: Whether to use HTTP/3 only.
    """

    arguments = ["--verbose", "--fail", "--insecure", "--ipv4", "--resolve", f"{host}:{_ats.https_port}:127.0.0.1"]
    if http3:
        arguments.append("--http3-only")
    for value in ech:
        arguments.extend(("--ech", value))
    arguments.append(f"https://{host}:{_ats.https_port}{path}")
    return _curl.run_for(_ats, shlex.join(arguments), timeout=15)


def reload(_ats: ATS, ech_filename: str, *, expect_success: bool = True) -> None:
    """Point the ECH record at ech_filename, touch ssl_multicert.yaml as for a key file replaced in place, and reload.

    :param _ats: Test-local ats configured by the test.
    :param ech_filename: New value of proxy.config.ssl.server.ech.filename.
    :param expect_success: Whether the reload must finish successfully.
    """

    result = _ats.traffic_ctl("config", "set", "proxy.config.ssl.server.ech.filename", ech_filename)
    assert result.returncode == 0, result.output
    (_ats.config_directory / "ssl_multicert.yaml").touch()
    # With -m, traffic_ctl waits for the reload and fails unless it succeeded.
    result = _ats.traffic_ctl("config", "reload", "-m", "-T", "30s", timeout=40)
    if expect_success:
        assert result.returncode == 0, result.output


def raw_client_output(_ats: ATS, services: ServiceFactory, label: str, *arguments: str) -> str:
    """Send a hand-built ClientHello carrying an ECH extension and return what the client saw.

    :param _ats: Test-local ats configured by the test.
    :param services: Factory owning support services and their cleanup.
    :param label: Name of this client run, unique within the test.
    :param arguments: Extra arguments for tls_ech_inner_client.py, such as the ECHClientHelloType.
    """

    client = services.process(
        f"raw-ech-client-{label}", [sys.executable, INNER_CLIENT, "127.0.0.1", str(_ats.https_port), INNER_NAME, *arguments]
    )
    return client.run(timeout=15).output


def metric(_ats: ATS, name: str) -> int:
    """Return the current value of one metric.

    :param _ats: Test-local ats configured by the test.
    :param name: Metric name.
    """

    result = _ats.traffic_ctl("metric", "get", name)
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def wait_for_metric_above(_ats: ATS, name: str, floor: int, timeout: float = 10) -> None:
    """Wait until a metric exceeds floor; ATS counts some events after the client has gone.

    :param _ats: Test-local ats configured by the test.
    :param name: Metric name.
    :param floor: Value the metric must exceed.
    :param timeout: Maximum number of seconds to wait.
    """

    deadline = time.monotonic() + timeout
    while metric(_ats, name) <= floor:
        assert time.monotonic() < deadline, f"{name} stayed at {floor}"
        time.sleep(0.1)


def test_tls_ech(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """ATS decrypts ECH with current and previous keys and handles every way a client can miss.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")
    if not curl_has_ech():
        pytest.skip("curl was built without ECH support")
    if curl.uses_uds:
        pytest.skip("ECH requires a TLS listener")
    quic = ats_factory.has_feature("TS_USE_QUIC") and Curl.supports("http3")

    _origin = configure_origin(services)
    _tunnel_origin = configure_tunnel_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin, _tunnel_origin=_tunnel_origin, enable_quic=quic)
    _origin.start()
    _tunnel_origin.start()
    _ats.start()

    current = config_list("ech-current.pem")
    previous = config_list("ech-previous.pem")
    unknown = config_list("ech-unknown.pem")

    # Decrypted with the current key: the inner name selects the certificate.
    result = request("/current", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output
    assert re.search(r"subject:.*CN=foo\.com", result.output), result.output

    # A previous key still decrypts, for clients holding an older DNS record.
    result = request("/previous", ("hard", f"ecl:{previous}"), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output

    # A key ATS does not hold: the handshake completes for the public name, and the client, which
    # requires ECH, gives up with an ech_required alert.
    ech_required = metric(_ats, "proxy.process.ssl.user_agent_ech_required")
    result = request("/unknown", ("hard", f"ecl:{unknown}"), _ats=_ats, _curl=curl)
    assert result.returncode != 0, result.output
    wait_for_metric_above(_ats, "proxy.process.ssl.user_agent_ech_required", ech_required)
    # The retry configs are the current key's ECHConfigList, never a previous key's.
    assert "no retry_configs" not in result.output, result.output
    assert current in result.output, result.output
    assert previous not in result.output, result.output

    # GREASE and a client without ECH are served on the outer ClientHello.
    result = request("/grease", ("grease",), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output
    result = request("/plain", (), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output

    # A blind tunnel picked by name works without ECH, but would forward the still encrypted outer
    # ClientHello when ECH was decrypted, so ATS fails that handshake instead of opening the tunnel.
    # The client fails either way, since the origin cannot decrypt ECH, so the check is that no
    # tunnel transaction starts.
    tunnel_transaction = f"CONNECT tunnel://127.0.0.1:{_tunnel_origin.https_port} HTTP/1.1"
    result = request("/", (), _ats=_ats, _curl=curl, host=TUNNEL_NAME)
    assert "tunneled!" in result.output, result.output
    tunnels = _ats.traffic_out.read_text(errors="replace").count(tunnel_transaction)
    assert tunnels > 0
    refused = metric(_ats, "proxy.process.ssl.total_ech_tunnel_refused")
    result = request("/", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl, host=TUNNEL_NAME)
    assert result.returncode != 0, result.output
    assert _ats.traffic_out.read_text(errors="replace").count(tunnel_transaction) == tunnels
    wait_for_metric_above(_ats, "proxy.process.ssl.total_ech_tunnel_refused", refused)

    if quic:
        accepted = metric(_ats, "proxy.process.ssl.total_ech_accepted")
        result = request("/h3", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl, http3=True)
        assert result.returncode == 0, result.output
        wait_for_metric_above(_ats, "proxy.process.ssl.total_ech_accepted", accepted)
        not_accepted = metric(_ats, "proxy.process.ssl.total_ech_not_accepted")
        # The ech_required count is not checked over QUIC: curl drops a rejected QUIC connection
        # without the CONNECTION_CLOSE that would carry it.
        result = request("/unknown", ("hard", f"ecl:{unknown}"), _ats=_ats, _curl=curl, http3=True)
        assert result.returncode != 0, result.output
        wait_for_metric_above(_ats, "proxy.process.ssl.total_ech_not_accepted", not_accepted)

    # Lower bounds: a client may retry on its own.
    accepted = 4 if quic else 3  # /current, /previous, the refused tunnel, and /h3
    assert metric(_ats, "proxy.process.ssl.total_ech_accepted") >= accepted
    assert metric(_ats, "proxy.process.ssl.total_ech_not_accepted") >= 2  # /unknown and /grease
    assert metric(_ats, "proxy.process.ssl.user_agent_ech_required") >= 1  # /unknown

    # A reload that keeps the same keys has nothing to warn about, even with OpenSSL's QUIC listener.
    reload(_ats, "ech-current.pem ech-previous.pem")
    assert QUIC_KEYS_WARNING not in _ats.diags_log.read_text(errors="replace")

    # A key file that fails to load leaves the previous keys in place.
    reload(_ats, "ech-no-key.pem", expect_success=False)
    wait_for_file_lines(_ats.diags_log, r"ECH key file .*ech-no-key\.pem: no PRIVATE KEY", 1)
    result = request("/after-failed-reload", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output

    # After the current key is dropped, only the remaining one decrypts.
    reload(_ats, "ech-previous.pem")
    result = request("/rotated", ("hard", f"ecl:{previous}"), _ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output
    result = request("/current", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl)
    assert result.returncode != 0, result.output
    if quic and ats_factory.has_feature("TS_HAS_OPENSSL_QUIC"):
        # OpenSSL's QUIC listener keeps the keys it started with until a restart, and says so.
        result = request("/h3", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl, http3=True)
        assert result.returncode == 0, result.output
        diags = _ats.diags_log.read_text(errors="replace")
        assert QUIC_KEYS_WARNING in diags
    elif quic:
        result = request("/h3", ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl, http3=True)
        assert result.returncode != 0, result.output

    log = wait_for_file_lines(_ats.log_directory / "ech_access.log", r"path=rotated", 1)
    # %<cqup> logs the path without its leading slash.
    for path in ("current", "previous", "after-failed-reload", "rotated"):
        assert f"sni={INNER_NAME} path={path} status=200" in log, log


def test_tls_ech_public_name_certificate(ats_factory: ATSFactory) -> None:
    """ATS warns about an ECH public name that no certificate covers, and about no other.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    ats.copy_to_ssl(
        SSL_DIRECTORY / "signed-foo-ec.pem",
        SSL_DIRECTORY / "signed-foo-ec.key",
        SSL_DIRECTORY / "signed-bar.pem",
        SSL_DIRECTORY / "signed-bar.key",
        SSL_DIRECTORY / "ech-public-ec.pem",
        SSL_DIRECTORY / "ech-public-uncovered.pem",
    )
    # foo.com is covered only by an ECDSA certificate other than the default one, which BoringSSL
    # stores apart from the others.
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {"ssl_cert_name": "signed-foo-ec.pem", "ssl_key_name": "signed-foo-ec.key"},
                {"ssl_cert_name": "signed-bar.pem", "ssl_key_name": "signed-bar.key", "dest_ip": "*"},
            ]
        }
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.ech.filename": "ech-public-ec.pem ech-public-uncovered.pem",
        }
    )
    ats.start()

    # The names are checked in file order, so a warning for foo.com would already be in the log.
    diags = wait_for_file_lines(ats.diags_log, r"no certificate covers the ECH public name uncovered\.example", 1)
    assert "no certificate covers the ECH public name foo.com" not in diags, diags


def test_tls_ech_delayed_client_hello_hook(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A ClientHello hook that holds the handshake does not make ATS count the same ECH ClientHello again.

    The TLS library calls the ClientHello callback again when the held handshake resumes. quiche and
    OpenSSL's QUIC stack also call it again while the hook is paused, which is where a repeated count
    would show.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")
    if not curl_has_ech():
        pytest.skip("curl was built without ECH support")
    if curl.uses_uds:
        pytest.skip("ECH requires a TLS listener")
    quic = ats_factory.has_feature("TS_USE_QUIC") and Curl.supports("http3")

    _origin = configure_origin(services)
    _tunnel_origin = configure_tunnel_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin, _tunnel_origin=_tunnel_origin, enable_quic=quic)
    # A ClientHello hook that reenables the connection two seconds later.
    _ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_hook_test.so")
    _ats.plugin_config.add_line("ssl_hook_test.so -client_hello=1")
    _origin.start()
    _tunnel_origin.start()
    _ats.start()

    current = config_list("ech-current.pem")
    paths = [("/delayed", False)] + ([("/delayed-h3", True)] if quic else [])
    for path, http3 in paths:
        accepted = metric(_ats, "proxy.process.ssl.total_ech_accepted")
        not_accepted = metric(_ats, "proxy.process.ssl.total_ech_not_accepted")
        result = request(path, ("hard", f"ecl:{current}"), _ats=_ats, _curl=curl, http3=http3)
        assert result.returncode == 0, result.output
        assert metric(_ats, "proxy.process.ssl.total_ech_accepted") == accepted + 1, path
        assert metric(_ats, "proxy.process.ssl.total_ech_not_accepted") == not_accepted, path


def configure_raw_client_ats(ats_factory: ATSFactory, *, with_keys: bool) -> ATS:
    """Create an ATS with a TLS listener for a client that sends hand-built ClientHellos.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param with_keys: Whether to configure ECH keys.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    ats.copy_to_ssl(
        SSL_DIRECTORY / "signed-foo.pem",
        SSL_DIRECTORY / "signed-foo.key",
        SSL_DIRECTORY / "signed-bar.pem",
        SSL_DIRECTORY / "signed-bar.key",
        SSL_DIRECTORY / "ech-current.pem",
    )
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {"ssl_cert_name": "signed-foo.pem", "ssl_key_name": "signed-foo.key"},
                {"ssl_cert_name": "signed-bar.pem", "ssl_key_name": "signed-bar.key", "dest_ip": "*"},
            ]
        }
    )
    records = {
        "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
        "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
    }
    if with_keys:
        records["proxy.config.ssl.server.ech.filename"] = "ech-current.pem"
    ats.records.update(records)
    return ats


@pytest.mark.parametrize(
    "extension_type",
    [
        pytest.param(1, id="inner_type_sent_directly"),
        pytest.param(2, id="undefined_type"),
    ],
)
def test_tls_ech_refuses_extension_it_cannot_decrypt(
    ats_factory: ATSFactory, services: ServiceFactory, extension_type: int
) -> None:
    """With ECH keys configured, a ClientHello carrying an ECH extension that was not decrypted is refused.

    The inner type marks a ClientHello that came out of an outer one, so no client sends it directly,
    and a type the standard does not define is never valid. Both get illegal_parameter. The client
    sends raw bytes, so no curl with ECH support is needed.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param extension_type: ECHClientHelloType the client puts in the extension.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")

    ats = configure_raw_client_ats(ats_factory, with_keys=True)
    ats.start()

    output = raw_client_output(ats, services, "refused", "--type", str(extension_type))
    assert f"alert {ILLEGAL_PARAMETER}" in output, output


def test_tls_ech_without_keys(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Without ECH keys, an ECH extension is left to the TLS library and nothing is counted.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")

    ats = configure_raw_client_ats(ats_factory, with_keys=False)
    ats.start()

    output = raw_client_output(ats, services, "no-keys")
    assert "server_hello" in output and "alert" not in output, output
    for name in (
        "proxy.process.ssl.total_ech_accepted",
        "proxy.process.ssl.total_ech_not_accepted",
        "proxy.process.ssl.total_ech_tunnel_refused",
        "proxy.process.ssl.user_agent_ech_required",
    ):
        assert metric(ats, name) == 0, name


def configure_live_update_ats(ats_factory: ATSFactory, *, _origin: OriginServer) -> ATS:
    """Configure ECH keys and a default certificate that a plugin replaces while ATS runs.

    The secret loader plugin reads certificates from the ssl directory below the certificate path, and
    replaces a certificate when its file changes.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param _origin: Test-local origin behind the remap rule.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    ats.copy_to_ssl(SSL_DIRECTORY / "signed-bar.pem", SSL_DIRECTORY / "signed-bar.key", SSL_DIRECTORY / "ech-current.pem")
    ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_secret_load_test.so")
    ats.plugin_config.add_line("ssl_secret_load_test.so")
    ats.set_ssl_multicert_yaml(
        {"ssl_multicert": [{"ssl_cert_name": "signed-bar.pem", "ssl_key_name": "signed-bar.key", "dest_ip": "*"}]}
    )
    ats.records.update(
        {
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory.parent),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory.parent),
            "proxy.config.ssl.server.ech.filename": "ssl/ech-current.pem",
            # The test plugin keeps its secrets in a map that is not safe to fill from several threads.
            "proxy.config.ssl.server.multicert.concurrency": 1,
            # The origin matches the Host header the client sent.
            "proxy.config.url_remap.pristine_host_hdr": 1,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "ssl_secret_load_test",
        }
    )
    # From the replacement that the test makes unreadable on purpose. The TLS library words its own error
    # differently, but every library names the PEM routines.
    ats.allow_errors(r"failed to load certificate chain from")
    ats.allow_errors(r"error:[0-9a-fA-F]+:PEM routines")
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}")
    return ats


def replace_atomically(path: Path, text: str) -> None:
    """Replace a file so that a reader never sees it half written, with a modification time of now.

    The secret loader plugin checks its files every few seconds and reloads one whose modification time is
    newer than the one it saw last, so the new content has to be complete the moment the file changes.

    :param path: File to replace.
    :param text: New content.
    """

    temporary = path.with_name(f"{path.name}.new")
    temporary.write_text(text)
    temporary.replace(path)


def default_certificate_output(_ats: ATS, _curl: Curl, path: str) -> str:
    """Connect without SNI, which gets ATS's default certificate, and return curl's TLS diagnostics.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    :param path: Request path, which selects the origin response.
    """

    arguments = [
        "--verbose",
        "--insecure",
        "--ipv4",
        "--header",
        f"Host: {INNER_NAME}",
        f"https://127.0.0.1:{_ats.https_port}{path}",
    ]
    result = _curl.run_for(_ats, shlex.join(arguments), timeout=15)
    assert result.returncode == 0, result.output
    return result.output


def test_tls_ech_live_certificate_update(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The default context keeps its ECH keys when a plugin replaces its certificate, and when the replacement cannot be loaded.

    A ClientHello with the inner extension is refused only by a default context that holds the ECH keys, so
    the refusal shows that the keys are there. The client sends raw bytes, so no curl with ECH support is
    needed. The keys failing to install on a replacement cannot be provoked, so that case is not covered.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    if not ats_factory.has_feature("TS_USE_ECH"):
        pytest.skip("ATS was built without ECH support")
    if curl.uses_uds:
        pytest.skip("ECH requires a TLS listener")

    _origin = configure_origin(services)
    _ats = configure_live_update_ats(ats_factory, _origin=_origin)
    _origin.start()
    _ats.start()

    output = default_certificate_output(_ats, curl, "/before")
    assert "signer.yahoo.com" in output and "signer2.yahoo.com" not in output, output
    output = raw_client_output(_ats, services, "before")
    assert f"alert {ILLEGAL_PARAMETER}" in output, output

    # The plugin compares modification times in whole seconds, so let one pass.
    time.sleep(2)
    replace_atomically(_ats.ssl_directory / "signed-bar.pem", (SSL_DIRECTORY / "signed2-bar.pem").read_text())
    wait_for_file_lines(_ats.traffic_out, r"updated cert for secret .*signed-bar\.pem", 1, timeout=20)
    output = default_certificate_output(_ats, curl, "/updated")
    assert "signer2.yahoo.com" in output, output
    output = raw_client_output(_ats, services, "updated")
    assert f"alert {ILLEGAL_PARAMETER}" in output, output

    # A replacement that cannot be loaded leaves the previous context in place, keys included.
    time.sleep(2)
    replace_atomically(_ats.ssl_directory / "signed-bar.pem", "not a certificate\n")
    wait_for_file_lines(_ats.traffic_out, r"updated cert for secret .*signed-bar\.pem", 2, timeout=20)
    output = default_certificate_output(_ats, curl, "/failed-update")
    assert "signer2.yahoo.com" in output, output
    output = raw_client_output(_ats, services, "failed-update")
    assert f"alert {ILLEGAL_PARAMETER}" in output, output
