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
"""Verify EC and RSA certificate secret updates with and without SNI."""

from pathlib import Path
import re
import shutil
import sys

import pytest

from tools.uranium.services import ATSFactory, ProceduralContext, ServiceFactory

HELPER = Path(__file__).parent / "ssl_secret_update.py"


@pytest.mark.parametrize(
    ("key_type", "default_has_name"),
    (("EC", True), ("RSA", True), ("EC", False)),
    ids=("ec_named", "rsa_named", "ec_unnamed"),
)
def test_tls_secret_update(
        ats_factory: ATSFactory, services: ServiceFactory, procedural_context: ProceduralContext, key_type: str,
        default_has_name: bool) -> None:
    """Check the peer certificate before and after replacing plugin-backed secrets.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the certificate and TLS client helper processes.
    :param procedural_context: Test sandbox that holds the generated certificates.
    :param key_type: Key algorithm of the default and named certificates.
    :param default_has_name: Whether the default certificate has a subject common name.
    """

    if shutil.which("openssl") is None:
        pytest.skip("OpenSSL is needed to generate test certificates.")

    certificates = procedural_context.run_directory / "certificates"
    command = [sys.executable, HELPER, "prepare", certificates, "--key-type", key_type]
    if not default_has_name:
        command.append("--no-default-name")
    result = services.process("prepare", command).run()
    assert result.returncode == 0, result.output

    ats = ats_factory.create("ts", enable_tls=True, enable_cache=False)
    # copy_to_ssl keeps the helper's backdated mtimes, which the plugin needs to detect a same-second rotation.
    ats.copy_to_ssl(*sorted(certificates.iterdir()))
    ats.copy_custom_plugin("{AtsTestPluginsDir}/ssl_secret_load_test.so")
    ats.plugin_config.add_line("ssl_secret_load_test.so")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "ssl_secret_load_test",
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory.parent),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory.parent),
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 2,
        })
    ats.set_ssl_multicert_yaml(
        {"ssl_multicert": [
            {
                "dest_ip": "*",
                "ssl_cert_name": "default.pem"
            },
            {
                "dest_ip": "",
                "ssl_cert_name": "named.pem"
            },
        ]})
    ats.remap_config.add_line("map / http://127.0.0.1:1")
    ats.start()

    # Peer certificate inspection and file replacement require a custom TLS client.
    command = [sys.executable, HELPER, "rotate", ats.ssl_directory, "--port", str(ats.https_port)]
    if not default_has_name:
        command.append("--default-first")
    rotation = services.process("rotate", command)
    for cert in ("default", "named"):
        rotation.stdout.contains(
            f"Verified updated {cert} certificate over TLS 1.2 and TLS 1.3",
            f"The {cert} certificate was replaced through the secret API.")
    result = rotation.run(timeout=45)
    assert result.returncode == 0, result.output

    ats.stop()
    diags = ats.diags_log.read_text(errors="replace")
    assert not re.search("ERROR:|Unrecognized configuration value", diags), diags
