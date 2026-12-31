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
"""Plugins that read Traffic Server's own certificate see the one an RSA+EC line presented to the client."""

import glob
import re
import shlex
import sys
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, ServiceFactory
from uranium_tests.tls.dual_cert import SSL_DIRECTORY, configure_dual_lines, issue_certificate, s_client, s_client_supports

TEST_DIRECTORY = Path(__file__).parent
SIGNER = SSL_DIRECTORY / "signer.pem"
COMMON_NAMES = {"ecdsa": "ec.example.com", "rsa": "rsa.example.com"}
REQUEST = "GET / HTTP/1.1\\r\\nHost: server.example.com\\r\\nConnection: close\\r\\n\\r\\n"
# Where a session is saved or resumed, s_client runs with -ign_eof and reads until the server closes after the response.
# Without it, s_client stops when its input ends, before it reads the TLS 1.3 session ticket that follows the handshake.
SEND = f"printf '%b' {shlex.quote(REQUEST)} |"

# Each plugin: the response header field in which the client finds the subject the plugin read.
REPORTED_FIELD = {
    "sslheaders": "Echo-SSL-Server-Subject",
    "lua": "Echo-X-Server-Subject",
    "txn_box": "Echo-X-Server-Subject",
    "cripts": "X-Client-Side-Subject",
}

LUA_SCRIPT = """
function do_remap()
  ts.client_request.header['X-Server-Subject'] = ts.client_request.server_cert_get_subject()
  return 0
end
"""

TXN_BOX_CONFIG = """
txn_box:
  - when: proxy-req
    do:
      - proxy-req-field<X-Server-Subject>: inbound-cert-local-subject-field<CN>
"""


def start_ats(ats_factory: ATSFactory, plugin: str, origin: str, handshake: str) -> ATS:
    """Start Traffic Server with an RSA+EC line whose certificates have different subjects, and @a plugin configured.

    The line lists the EC certificate first and the RSA certificate last.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param plugin: Key in REPORTED_FIELD naming the plugin under test.
    :param origin: URL of the origin requests are mapped to.
    :param handshake: Key in HANDSHAKES; "rpk" offers raw public keys and "resumed" issues session tickets.
    """

    directory = ats_factory.run_directory / "certificates"
    certificates = {
        client: issue_certificate(
            directory, f"leaf-{client}", key_type, SIGNER, SIGNER.with_suffix(".key"), serial, common_name=COMMON_NAMES[client]
        )
        for client, key_type, serial in (("ecdsa", "ec", 0x3EC), ("rsa", "rsa", 0x35A))
    }

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False, enable_cripts=plugin == "cripts")
    if plugin != "cripts" and not ats.plugin_exists(f"{'tslua' if plugin == 'lua' else plugin}.so"):
        pytest.skip(f"the {plugin} plugin was not built")
    configure_dual_lines(ats, ("*", certificates.values()), **({"ssl_rpk_enabled": 1} if handshake == "rpk" else {}))
    if handshake == "resumed":
        ats.records.update({"proxy.config.ssl.server.session_ticket.enable": 1})

    remap_plugin = ""
    if plugin == "sslheaders":
        ats.plugin_config.add_line("sslheaders.so SSL-Server-Subject=server.subject")
    elif plugin == "lua":
        ats.write_config_file("server_cert.lua", LUA_SCRIPT)
        remap_plugin = f" @plugin=tslua.so @pparam={ats.config_directory / 'server_cert.lua'}"
    elif plugin == "txn_box":
        ats.write_config_file("server_cert.txnbox.yaml", TXN_BOX_CONFIG)
        # txn_box reads its argument as a glob pattern, and the test's directory name holds brackets.
        config = glob.escape(str(ats.config_directory / "server_cert.txnbox.yaml"))
        ats.plugin_config.add_line(f"txn_box.so --key txn_box {config}")
    else:
        ats.copy_to_config(TEST_DIRECTORY / "dual_cert_server_cert.cript")
        remap_plugin = " @plugin=dual_cert_server_cert.cript"
    ats.remap_config.add_line(f"map https://server.example.com {origin}{remap_plugin}")
    ats.start()
    return ats


def response_field(output: str, name: str) -> str | None:
    """Return the value of the response header field @a name in s_client's output, if present.

    :param output: s_client output holding an HTTP/1.1 response.
    :param name: Header field name.
    """

    match = re.search(rf"^{re.escape(name)}: (.*?)\r?$", output, re.MULTILINE | re.IGNORECASE)
    return match.group(1) if match else None


def fetch(ats: ATS, plugin: str, client: str, label: str, options: str, stdin: str) -> str:
    """Send a request over TLS 1.3 as @a client and return s_client's output, checking the request succeeded.

    :param ats: The running Traffic Server.
    :param plugin: Key in REPORTED_FIELD naming the plugin under test.
    :param client: Key in CLIENT_OPTIONS naming the key type the client accepts.
    :param label: Description of the request for assertion messages.
    :param options: Further s_client options.
    :param stdin: Shell text that supplies the request on s_client's standard input.
    """

    result = s_client(ats, "tls1_3", client, f"-servername server.example.com {options}", stdin=stdin)
    assert result.returncode == 0, f"{plugin}, {label}: {result.output}"
    assert "HTTP/1.1 200" in result.output, f"{plugin}, {label}: {result.output}"
    return result.output


def assert_reported(plugin: str, label: str, output: str, certificate: str) -> None:
    """Check that @a plugin reported the subject of the certificate issued for @a certificate clients, and not the other.

    :param plugin: Key in REPORTED_FIELD naming the plugin under test.
    :param label: Description of the request for assertion messages.
    :param output: s_client output holding the response.
    :param certificate: Key in COMMON_NAMES naming the certificate the plugin must report.
    """

    expected = COMMON_NAMES[certificate]
    other = next(name for key, name in COMMON_NAMES.items() if key != certificate)
    reported = response_field(output, REPORTED_FIELD[plugin])
    assert reported is not None and expected in reported and other not in reported, (
        f"{plugin}, {label}: reported {reported!r}, expected the subject {expected}: {output}"
    )


HANDSHAKES = ("full", "rpk", "resumed")


@pytest.mark.parametrize("handshake", HANDSHAKES)
@pytest.mark.parametrize("plugin", list(REPORTED_FIELD))
def test_dual_cert_plugin_reads_server_certificate(
    ats_factory: ATSFactory, services: ServiceFactory, plugin: str, handshake: str
) -> None:
    """Each plugin reports the subject of the certificate Traffic Server presented to an ECDSA-only and an RSA-only client.

    "full": each client gets its own certificate. "rpk": each client asks for a raw public key and gets its own key type's
    key, and the plugin reports the certificate that holds that key. "resumed": each client resumes the session the other
    got, so no certificate is sent. On BoringSSL, Traffic Server picks the line's certificate for the client's key type
    before the session is looked up, and the plugin reports that one. OpenSSL picks a certificate only for full
    handshakes, so a resumed connection keeps the one the line loaded last, the RSA certificate, for either client.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning the origin.
    :param plugin: Key in REPORTED_FIELD naming the plugin under test.
    :param handshake: Key in HANDSHAKES naming the kind of handshake each client completes.
    """

    if plugin == "cripts" and not ats_factory.has_feature("TS_HAS_CRIPTS"):
        pytest.skip("ATS was built without cripts")
    if handshake == "rpk" and not ats_factory.has_feature("TS_USE_RPK"):
        pytest.skip("ATS was built without raw public key support")
    if handshake == "rpk" and not s_client_supports("-enable_server_rpk"):
        pytest.skip("openssl s_client cannot ask for a server raw public key")
    port = services.allocate_port()
    origin = services.process("origin", [sys.executable, TEST_DIRECTORY / "dual_cert_echo_origin.py", str(port)], ready_port=port)
    ats = start_ats(ats_factory, plugin, f"http://127.0.0.1:{port}", handshake)
    origin.start()

    if handshake == "full":
        for client in COMMON_NAMES:
            output = fetch(ats, plugin, client, f"{client} client", "-quiet", SEND)
            assert_reported(plugin, f"{client} client", output, client)
    elif handshake == "rpk":
        for client in COMMON_NAMES:
            label = f"{client} client with a raw public key"
            output = fetch(ats, plugin, client, label, "-enable_server_rpk -ign_eof", SEND)
            assert "Server-to-client raw public key negotiated" in output, f"{plugin}, {label}: no raw public key: {output}"
            assert_reported(plugin, label, output, client)
    else:
        last_loaded = list(COMMON_NAMES)[-1]
        for first, second in (("ecdsa", "rsa"), ("rsa", "ecdsa")):
            session = shlex.quote(str(ats.run_directory / f"{first}.session"))
            label = f"{first} client"
            output = fetch(ats, plugin, first, label, f"-sess_out {session} -ign_eof", SEND)
            assert "\nNew, " in output, f"{plugin}, {label}: {output}"
            assert_reported(plugin, label, output, first)

            label = f"{second} client resuming the {first} client's session"
            output = fetch(ats, plugin, second, label, f"-sess_in {session} -ign_eof", SEND)
            assert "\nReused, " in output, f"{plugin}, {label}: the session was not resumed: {output}"
            assert_reported(plugin, label, output, second if "BoringSSL" in ats.tls_library() else last_loaded)
