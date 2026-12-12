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
"""An H2 origin connection keeps the sni.yaml next-hop settings of its own handshake."""

from pathlib import Path

from tools.uranium.services import ATS, ATSFactory, ServiceFactory, VerifierServer
from tools.uranium.services.service_utils import wait_for_metric

TEST_DIRECTORY = Path(__file__).parent
REPLAY = TEST_DIRECTORY / "h2_origin_next_hop_reload.replay.yaml"
SSL_DIRECTORY = TEST_DIRECTORY.parent / "tls" / "ssl"

# The reload gives the origin name a next-hop entry it lacked, which changes the
# verification policy a new handshake for that name runs under.
SNI_BEFORE_RELOAD = "sni:\n  - fqdn: b.wild.com\n    verify_server_policy: PERMISSIVE\n"
SNI_AFTER_RELOAD = "sni:\n  - fqdn: a.wild.com\n    verify_server_policy: PERMISSIVE\n"

# The connection from before the reload carries no later request, and the one
# opened after it carries both.
EXPECTED_CONNECTIONS = 2
EXPECTED_STREAMS = 3


def test_h2_origin_next_hop_reload(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """An sni.yaml reload keeps earlier origin connections from carrying new requests.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    dns = services.dns("dns", default="127.0.0.1")
    server = services.verifier_server(
        "origin", REPLAY, ssl_cert=SSL_DIRECTORY / "combo-signed-wild.pem", ca_cert=SSL_DIRECTORY / "signer.pem"
    )
    ats = configure_ats(ats_factory, server, dns.port)

    dns.start()
    server.start()
    ats.start()

    run_client(services, ats, "before-reload")
    reload_sni_yaml(ats, SNI_AFTER_RELOAD)
    run_client(services, ats, "after-reload-1")
    run_client(services, ats, "after-reload-2")

    wait_for_metric(ats, "proxy.process.http2.total_server_streams", EXPECTED_STREAMS)
    wait_for_metric(ats, "proxy.process.http2.total_server_connections", EXPECTED_CONNECTIONS)


def configure_ats(ats_factory: ATSFactory, server: VerifierServer, dns_port: int) -> ATS:
    """Configure ATS to share H2 origin connections and verify the origin by name.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param server: The TLS origin that the remap rule targets.
    :param dns_port: Port of the nameserver resolving the origin name to loopback.
    """

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    ats.use_nameserver(dns_port)
    ats.copy_to_ssl(SSL_DIRECTORY / "signer.pem")
    ats.records.update(
        {
            "proxy.config.ssl.client.CA.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.client.CA.cert.filename": "signer.pem",
            "proxy.config.ssl.client.alpn_protocols": "h2,http/1.1",
            "proxy.config.ssl.client.verify.server.policy": "ENFORCED",
            "proxy.config.ssl.client.verify.server.properties": "ALL",
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 1,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|http_ss|ssl_verify|config",
            "proxy.config.http.server_session_sharing.pool": "global",
            "proxy.config.http.server_session_sharing.match": "ip,sni,cert",
        }
    )
    ats.remap_config.add_line(f"map /a/ https://a.wild.com:{server.https_port}/a/")
    ats.write_config_file("sni.yaml", SNI_BEFORE_RELOAD)
    return ats


def run_client(services: ServiceFactory, ats: ATS, key: str) -> None:
    """Send the one replay session whose uuid is @a key and wait for it to finish.

    :param services: Factory owning support services and their cleanup.
    :param ats: The proxy the client connects to.
    :param key: The uuid of the transaction to send.
    """

    services.verifier_client(f"client-{key}", REPLAY, http_ports=[ats.http_port], keys=[key]).run(timeout=60)


def reload_sni_yaml(ats: ATS, document: str) -> None:
    """Replace sni.yaml and wait until ATS has loaded the replacement.

    :param ats: The proxy whose sni.yaml is replaced.
    :param document: The replacement sni.yaml content.
    """

    (ats.config_directory / "sni.yaml").write_text(document)
    result = ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    assert result.returncode == 0, result.output
