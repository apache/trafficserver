#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under
#  the Apache License, Version 2.0 (the "License"); you may not
#  use this file except in compliance with the License.  You may
#  obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Verify that HTTP/3 connections get the sni.yaml actions for their server name."""

from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, ServiceFactory, wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent
SSL_DIRECTORY = TEST_DIRECTORY.parent / "tls" / "ssl"

SERVED = "status=200 resumed=False"
RESUMED = "status=200 resumed=True"
# QUIC reports a TLS alert as 0x100 plus the alert number (RFC 9001 section 4.8).
REFUSED_BY_ACTION = "refused error=0x150"  # internal_error
REFUSED_UNKNOWN_CA = "refused error=0x130"  # unknown_ca
REFUSED_NO_CERTIFICATE = "refused error=0x174"  # certificate_required
REFUSED_BY_PLUGIN = "refused error=0x150"  # internal_error

MULTICERT = {"ssl_multicert": [{"dest_ip": "*", "ssl_cert_name": "server.pem", "ssl_key_name": "server.key"}]}

SNI_YAML = """sni:
- fqdn: quic-off.example.com
  quic: off
- fqdn: allowed.example.com
  ip_allow: 127.0.0.1
- fqdn: denied.example.com
  ip_allow: 192.0.2.0/24
- fqdn: open.example.com
  verify_client: NONE
- fqdn: aaa.example.com
  verify_client: STRICT
  verify_client_ca_certs:
    file: {ssl}/aaa-ca.pem
- fqdn: bbb.example.com
  verify_client: STRICT
  verify_client_ca_certs:
    file: {ssl}/bbb-ca.pem
- fqdn: tls12.example.com
  valid_tls_version_max_in: TLSv1_2
- fqdn: tls12-list.example.com
  valid_tls_versions_in: [ TLSv1_2 ]
- fqdn: tls12-or-later.example.com
  valid_tls_version_min_in: TLSv1_2
- fqdn: no-ticket.example.com
  ssl_ticket_enabled: 0
- fqdn: global-ca.example.com
  verify_client: STRICT
- fqdn: missing-ca.example.com
  verify_client: STRICT
  verify_client_ca_certs:
    file: {ssl}/removed-ca.pem
"""


def start_ats(
    ats_factory: ATSFactory, services: ServiceFactory, *, has_paused_hook: bool = False, verified_name: str | None = None
) -> ATS:
    """Start an origin and a proxy whose sni.yaml treats each server name differently.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param has_paused_hook: Load a ClientHello hook that reenables later, so OpenSSL repeats the ClientHello callback.
    :param verified_name: The only client certificate name that two VERIFY_CLIENT hooks accept, or None to load no such hook.
    """
    if not ats_factory.has_feature("TS_HAS_OPENSSL_QUIC"):
        pytest.skip("Requires OpenSSL's QUIC: sni.yaml actions do not reach a quiche connection")
    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n", "body": "hello"},
    )
    ats = ats_factory.create("ts", enable_tls=True, enable_quic=True, enable_cache=False)
    ats.set_startup_timeout(60)
    ats.copy_to_ssl(*(SSL_DIRECTORY / name for name in ("server.pem", "server.key", "aaa-ca.pem", "bbb-ca.pem", "signer.pem")))
    ats.set_ssl_multicert_yaml(MULTICERT)
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "quic|ssl_sni|ssl_verify|ssl_hook_test|ssl_client_verify_test",
            "proxy.config.quic.server.stateless_retry_enabled": 0,
            "proxy.config.ssl.CA.cert.filename": str(ats.ssl_directory / "signer.pem"),
            "proxy.config.ssl.server.session_ticket.enable": 1,
            "proxy.config.ssl.server.ticket_key.filename": str(TEST_DIRECTORY.parent / "tls" / "file.ticket"),
        }
    )
    ats.write_config_file("sni.yaml", SNI_YAML.format(ssl=ats.ssl_directory))
    if has_paused_hook:
        ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_hook_test.so")
        ats.plugin_config.add_line("ssl_hook_test.so -client_hello=1")
    if verified_name is not None:
        ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_client_verify_test.so")
        ats.plugin_config.add_line(f"ssl_client_verify_test.so -count=2 -good={verified_name}")
    origin.start()
    ats.start()
    return ats


def fetch(
    ats: ATS,
    server_name: str,
    *,
    certificate: str | None = None,
    save_ticket: Path | None = None,
    offer_ticket: Path | None = None,
    has_ticket_count: bool = False,
) -> str:
    """Send one HTTP/3 request and return the client's description of its outcome.

    :param ats: Running proxy.
    :param server_name: TLS server name and request authority to send.
    :param certificate: Client certificate basename in the TLS tests' directory, or None to present none.
    :param save_ticket: File to save a session ticket to.
    :param offer_ticket: File holding a session ticket to offer.
    :param has_ticket_count: Add the number of session tickets the proxy issued to the description.
    """
    command = [sys.executable, TEST_DIRECTORY / "py_h3_client" / "h3_sni_policy.py", str(ats.https_port), server_name]
    if certificate is not None:
        command += ["--certificate", SSL_DIRECTORY / f"{certificate}.pem"]
    if save_ticket is not None:
        command += ["--save-ticket", save_ticket]
    if offer_ticket is not None:
        command += ["--offer-ticket", offer_ticket]
    if has_ticket_count:
        command.append("--count-tickets")
    result = ats.run(*command)
    assert result.returncode == 0, result.output
    return result.stdout.strip()


def replace_file(path: Path, content: bytes) -> None:
    """Replace a configuration file so that Traffic Server sees that it changed.

    :param path: File to replace.
    :param content: New contents of the file.
    """
    # Reloads compare modification times, which may have a resolution of one second.
    mtime = path.stat().st_mtime + 2
    path.write_bytes(content)
    os.utime(path, (mtime, mtime))


def reload(ats: ATS, token: str, *, is_valid: bool = True) -> None:
    """Reload the configuration and wait until it is in force or has been rejected.

    :param ats: Running proxy.
    :param token: Unique name for the reload.
    :param is_valid: Whether the reload is expected to succeed.
    """
    result = ats.traffic_ctl("config", "reload", "-m", "-t", token, "-w", "1", "-r", "0.5", "-T", "30s")
    assert (result.returncode == 0) == is_valid, result.output


@pytest.mark.parametrize("has_paused_hook", (False, True), ids=("no-hook", "paused-client-hello"))
def test_h3_sni_actions(ats_factory: ATSFactory, services: ServiceFactory, has_paused_hook: bool) -> None:
    """The actions that decide whether to accept a connection apply to HTTP/3 as they do to TLS over TCP.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param has_paused_hook: Whether a ClientHello hook pauses each handshake.
    """
    ats = start_ats(ats_factory, services, has_paused_hook=has_paused_hook)
    # Traffic Server reports the missing client CA file, along with the errors OpenSSL queued for it.
    ats.allow_errors(r"removed-ca\.pem|SSL::\d+:error:")
    cases = (
        # server name, client certificate, outcome
        ("unlisted.example.com", None, SERVED),
        ("quic-off.example.com", None, REFUSED_BY_ACTION),
        ("QUIC-OFF.example.com", None, REFUSED_BY_ACTION),
        ("allowed.example.com", None, SERVED),
        ("denied.example.com", None, REFUSED_BY_ACTION),
        ("tls12.example.com", None, REFUSED_BY_ACTION),
        ("tls12-list.example.com", None, REFUSED_BY_ACTION),
        ("tls12-or-later.example.com", None, SERVED),
        ("no-ticket.example.com", None, SERVED),
        ("open.example.com", None, SERVED),
        ("aaa.example.com", None, REFUSED_NO_CERTIFICATE),
        ("aaa.example.com", "aaa-signed", SERVED),
        ("aaa.example.com", "bbb-signed", REFUSED_UNKNOWN_CA),
        ("bbb.example.com", "bbb-signed", SERVED),
        ("global-ca.example.com", "signed-foo", SERVED),
        ("global-ca.example.com", "bbb-signed", REFUSED_UNKNOWN_CA),
        ("missing-ca.example.com", "aaa-signed", REFUSED_BY_ACTION),
    )
    outcomes = {(name, certificate): fetch(ats, name, certificate=certificate) for name, certificate, _ in cases}
    assert outcomes == {(name, certificate): outcome for name, certificate, outcome in cases}


@pytest.mark.parametrize("has_paused_hook", (False, True), ids=("no-hook", "paused-client-hello"))
def test_h3_ticket_verify_client_scope(ats_factory: ATSFactory, services: ServiceFactory, has_paused_hook: bool) -> None:
    """A session resumes only under the verify_client policy that accepted it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param has_paused_hook: Whether a ClientHello hook pauses each handshake.
    """
    ats = start_ats(ats_factory, services, has_paused_hook=has_paused_hook)
    open_ticket = ats.run_directory / "open.ticket"
    aaa_ticket = ats.run_directory / "aaa.ticket"

    assert fetch(ats, "open.example.com", save_ticket=open_ticket) == SERVED
    assert fetch(ats, "open.example.com", offer_ticket=open_ticket) == RESUMED
    assert fetch(ats, "aaa.example.com", offer_ticket=open_ticket) == REFUSED_NO_CERTIFICATE

    assert fetch(ats, "aaa.example.com", certificate="aaa-signed", save_ticket=aaa_ticket) == SERVED
    assert fetch(ats, "aaa.example.com", offer_ticket=aaa_ticket) == RESUMED
    assert fetch(ats, "bbb.example.com", offer_ticket=aaa_ticket) == REFUSED_NO_CERTIFICATE


def test_h3_verify_client_hook(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Every VERIFY_CLIENT hook runs for an HTTP/3 client certificate, and can reject one that its CA signed.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    ats = start_ats(ats_factory, services, verified_name="aaa-signed")

    assert fetch(ats, "aaa.example.com", certificate="aaa-signed") == SERVED
    traffic_out = ats.traffic_out.read_text(errors="replace")
    hook_calls = re.findall(r"Client verify callback ([0-9]+) \S+ - event is good good HS", traffic_out)
    assert set(hook_calls) == {"0", "1"}, traffic_out

    assert fetch(ats, "bbb.example.com", certificate="bbb-signed") == REFUSED_BY_PLUGIN


def test_h3_global_client_ca_reload(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Replacing the global client CA takes effect for new HTTP/3 connections once the configuration is reloaded.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    ats = start_ats(ats_factory, services)
    ticket = ats.run_directory / "global.ticket"
    bundle = ats.ssl_directory / "signer.pem"

    assert fetch(ats, "global-ca.example.com", certificate="signed-foo", save_ticket=ticket) == SERVED

    replace_file(bundle, (SSL_DIRECTORY / "bbb-ca.pem").read_bytes())
    reload(ats, "replace-ca")

    assert fetch(ats, "global-ca.example.com", offer_ticket=ticket) == REFUSED_NO_CERTIFICATE
    assert fetch(ats, "global-ca.example.com", certificate="signed-foo") == REFUSED_UNKNOWN_CA
    assert fetch(ats, "global-ca.example.com", certificate="bbb-signed") == SERVED
    assert fetch(ats, "aaa.example.com", certificate="aaa-signed") == SERVED


def test_h3_failed_reload_client_ca(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A session is bound to the client CA that verified it, not to one from a reload that failed to replace it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    ats = start_ats(ats_factory, services)
    ats.allow_errors(r"missing\.(pem|key)|failed to load|SSL::\d+:error:")
    ticket = ats.run_directory / "global.ticket"
    multicert = ats.ssl_multicert_config.path
    valid_multicert = multicert.read_bytes()

    # The certificate configuration, which holds the client CA store, fails to load and stays as it was.
    replace_file(ats.ssl_directory / "signer.pem", (SSL_DIRECTORY / "bbb-ca.pem").read_bytes())
    replace_file(multicert, valid_multicert.replace(b"server.", b"missing."))
    reload(ats, "broken-certificate", is_valid=False)
    assert fetch(ats, "global-ca.example.com", certificate="bbb-signed") == REFUSED_UNKNOWN_CA
    assert fetch(ats, "global-ca.example.com", certificate="signed-foo", save_ticket=ticket) == SERVED
    assert fetch(ats, "global-ca.example.com", offer_ticket=ticket) == RESUMED

    replace_file(multicert, valid_multicert)
    reload(ats, "repaired-certificate")
    assert fetch(ats, "global-ca.example.com", certificate="bbb-signed") == SERVED
    assert fetch(ats, "global-ca.example.com", offer_ticket=ticket) == REFUSED_NO_CERTIFICATE


def test_h3_client_ca_replaced_during_handshake(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A handshake uses one client CA throughout, even if the CA's file is replaced before the handshake ends.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    ats = start_ats(ats_factory, services, has_paused_hook=True)

    with ThreadPoolExecutor() as executor:
        outcome = executor.submit(fetch, ats, "aaa.example.com", certificate="aaa-signed")
        # The hook runs after the SNI actions have loaded the CA, and pauses the handshake for two seconds.
        wait_for_file_lines(ats.traffic_out, "Client Hello callback 0", 1)
        replace_file(ats.ssl_directory / "aaa-ca.pem", (SSL_DIRECTORY / "bbb-ca.pem").read_bytes())
        assert outcome.result() == SERVED

    assert fetch(ats, "aaa.example.com", certificate="aaa-signed") == REFUSED_UNKNOWN_CA
    assert fetch(ats, "aaa.example.com", certificate="bbb-signed") == SERVED


def test_h3_tickets_disabled_by_reload(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Once a reload disables session tickets for a host, it neither accepts the tickets it issued nor issues new ones.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    ats = start_ats(ats_factory, services)
    ticket = ats.run_directory / "open.ticket"
    sni_yaml = ats.config_directory / "sni.yaml"
    open_entry = b"- fqdn: open.example.com\n"

    assert fetch(ats, "open.example.com", save_ticket=ticket, has_ticket_count=True) == f"{SERVED} tickets=2"
    assert fetch(ats, "open.example.com", offer_ticket=ticket) == RESUMED

    replace_file(sni_yaml, sni_yaml.read_bytes().replace(open_entry, open_entry + b"  ssl_ticket_enabled: 0\n"))
    reload(ats, "disable-tickets")
    assert fetch(ats, "open.example.com", offer_ticket=ticket, has_ticket_count=True) == f"{SERVED} tickets=0"
