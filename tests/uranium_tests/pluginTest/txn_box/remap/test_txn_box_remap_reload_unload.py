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
"""Verify a remap reload unloads the txn_box copy it replaces.

With dynamic plugin reload, each remap reload loads a fresh copy of the
plugin and closes the old one once the old remap table is released. Per
thread state with a destructor, registered by a thread that matched a
regular expression, would keep the old copy mapped for the life of that
event thread.
"""

from pathlib import Path
import sys
import time

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

TXN_BOX_CONFIG = """\
txn_box:
- with: ua-req-path
  select:
  - rxp: "^reload/(.*)$"
    do:
    - var<tail>: "{1}"
- when: proxy-rsp
  do:
  - proxy-rsp-field<X-Rxp-Tail>: var<tail>
"""

REQUEST_COUNT = 8


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the origin that answers every proxied request.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /reload/one HTTP/1.1\r\nHost: base.ex\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"},
    )
    return origin


def remap_lines(ats: ATS, origin: OriginServer, generation: int) -> list[str]:
    """Render the remap rule, with a comment that makes each generation's file differ.

    :param ats: Traffic Server whose configuration directory holds the txn_box file.
    :param origin: Origin the remap rule forwards to.
    :param generation: Reload generation written into the comment.
    """

    config = ats.config_directory / "reload.txnbox.yaml"
    return [
        f"# generation {generation}",
        f"map http://base.ex/ http://127.0.0.1:{origin.port}/ @plugin=txn_box.so @pparam=--key=txn_box @pparam={config}",
    ]


def configure_ats(ats_factory: ATSFactory, origin: OriginServer) -> ATS:
    """Configure txn_box as a remap plugin with a regular expression it matches on every request.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Origin the remap rule forwards to.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("txn_box.so"):
        pytest.skip("txn_box.so is required")
    ats.records.update(
        {
            "proxy.config.plugin.dynamic_reload_mode": 1,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "plugin_factory|plugin_dso|txn_box",
        }
    )
    ats.write_config_file("reload.txnbox.yaml", TXN_BOX_CONFIG)
    ats.remap_config.add_lines(remap_lines(ats, origin, 0))
    return ats


def request(ats: ATS, curl: Curl) -> None:
    """Send one request through the regular expression and check it matched.

    :param ats: Traffic Server receiving the request.
    :param curl: Transport-aware curl command runner.
    """

    result = curl.run_for(
        ats,
        f"-s -i --resolve 'base.ex:{ats.http_port}:127.0.0.1' 'http://base.ex:{ats.http_port}/reload/one'",
    )
    assert result.returncode == 0, result.output
    assert "X-Rxp-Tail: one" in result.output, result.output


def mapped_copies(ats: ATS) -> set[str]:
    """Return the runtime copies of txn_box.so mapped into Traffic Server.

    :param ats: Traffic Server whose address space is read.
    """

    pid = int((ats.runtime_directory / "server.lock").read_text().split()[0])
    runtime = str(ats.runtime_directory)
    copies = set()
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(maxsplit=5)
        if len(fields) == 6 and fields[5].startswith(runtime) and fields[5].endswith("txn_box.so"):
            copies.add(fields[5])
    return copies


def reload(ats: ATS, token: str) -> None:
    """Schedule a configuration reload and wait for it to succeed.

    :param ats: Traffic Server to reload.
    :param token: Token naming this reload.
    """

    result = ats.traffic_ctl("config", "reload", "--token", token)
    assert result.returncode == 0, result.output
    deadline = time.monotonic() + 15
    latest = ""
    while time.monotonic() < deadline:
        latest = ats.traffic_ctl("config", "status", "--token", token).output.lower()
        if "success" in latest:
            return
        if "failed" in latest:
            break
        time.sleep(0.1)
    raise AssertionError(f"Reload {token!r} did not succeed:\n{latest}")


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="reads /proc/<pid>/maps")
def test_txn_box_remap_reload_unload(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The txn_box copy replaced by a remap reload is unmapped once its remap table is released.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin)

    origin.start()
    ats.start()
    for _ in range(REQUEST_COUNT):
        request(ats, curl)
    before = mapped_copies(ats)
    assert len(before) == 1, before

    (ats.config_directory / "remap.config").write_text("\n".join(remap_lines(ats, origin, 1)) + "\n")
    reload(ats, "remap-generation-1")
    for _ in range(REQUEST_COUNT):
        request(ats, curl)

    deadline = time.monotonic() + 30
    after = mapped_copies(ats)
    while after & before and time.monotonic() < deadline:
        time.sleep(0.5)
        after = mapped_copies(ats)
    assert len(after) == 1 and not after & before, f"before reload: {before}, after reload: {after}"
