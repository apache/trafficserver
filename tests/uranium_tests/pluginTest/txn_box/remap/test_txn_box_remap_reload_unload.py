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

With dynamic plugin reload, a remap reload loads a fresh copy of a plugin
whose file changed and closes the old copy once nothing references it,
normally when the old remap table is released. On glibc, per thread state
with a destructor, registered by a thread that matched a regular
expression, would keep the old copy mapped for the life of that event
thread.
"""

from pathlib import Path
import shutil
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


def remap_line(ats: ATS, origin: OriginServer) -> str:
    """Render the remap rule that runs txn_box.

    :param ats: Traffic Server whose configuration directory holds the txn_box file.
    :param origin: Origin the remap rule forwards to.
    """

    config = ats.config_directory / "reload.txnbox.yaml"
    return f"map http://base.ex/ http://127.0.0.1:{origin.port}/ @plugin=txn_box.so @pparam=--key=txn_box @pparam={config}"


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
    ats.remap_config.add_lines([remap_line(ats, origin)])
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
    """Return the runtime copies of txn_box.so mapped into Traffic Server, including copies whose file was removed.

    :param ats: Traffic Server whose address space is read.
    """

    runtime = Path(ats.replace_placeholders("{RUNTIME_DIR}"))
    pid = int((runtime / "server.lock").read_text().split()[0])
    copies = set()
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(maxsplit=5)
        if len(fields) < 6:
            continue
        # The factory removes a copy's file when it closes it, so a copy that stays mapped is listed as deleted.
        path = fields[5].removesuffix(" (deleted)")
        if path.startswith(str(runtime)) and path.endswith("txn_box.so"):
            copies.add(path)
    return copies


def replace_plugin_file(ats: ATS) -> None:
    """Give txn_box.so a new file in the run root, as deploying a new build would.

    :param ats: Traffic Server whose plugin directory links to the installed txn_box.so.
    """

    plugin = Path(ats.environment["PROXY_CONFIG_PLUGIN_PLUGIN_DIR"]) / "txn_box.so"
    installed = plugin.resolve()
    plugin.unlink()
    shutil.copy(installed, plugin)


def unloaded(ats: ATS) -> bool:
    """Return whether Traffic Server logged closing a txn_box copy.

    :param ats: Traffic Server whose logs are read.
    """

    return any(
        log.is_file() and "unloading plugin DSO 'txn_box.so'" in log.read_text(errors="replace")
        for log in (ats.diags_log, ats.traffic_out)
    )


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

    replace_plugin_file(ats)
    ats.remap_config.path.write_text(remap_line(ats, origin) + "\n")
    result = ats.traffic_ctl("config", "reload", "-m", "-t", "remap-new-plugin", "-T", "15s")
    assert result.returncode == 0, result.output
    for _ in range(REQUEST_COUNT):
        request(ats, curl)

    deadline = time.monotonic() + 30
    after = mapped_copies(ats)
    while (after & before or not unloaded(ats)) and time.monotonic() < deadline:
        time.sleep(0.5)
        after = mapped_copies(ats)
    assert unloaded(ats), f"the old txn_box copy was never closed; mapped: {after}"
    assert len(after) == 1 and not after & before, f"closed, but still mapped. Before reload: {before}, after reload: {after}"
