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

import ctypes
import platform
import re
import shutil
from pathlib import Path

import pytest

from tools.uranium.runtime import TestRuntime
from tools.uranium.services import ATS, Curl, ServiceFactory

_SYS_LANDLOCK_CREATE_RULESET = 444
_LANDLOCK_CREATE_RULESET_VERSION = 1


def _landlock_abi() -> int:
    """Return the kernel's Landlock ABI version, or 0 when Landlock is unavailable."""

    if platform.system() != "Linux":
        return 0
    libc = ctypes.CDLL(None, use_errno=True)
    return max(0, libc.syscall(_SYS_LANDLOCK_CREATE_RULESET, None, 0, _LANDLOCK_CREATE_RULESET_VERSION))


def _require_sandbox_support(ats: ATS) -> None:
    """Skip the test unless both the build and the kernel support the sandbox.

    :param ats: Traffic Server instance whose build features are checked.
    """

    if not ats.has_feature("TS_HAS_LANDLOCK"):
        pytest.skip("traffic_server was built without Landlock support")
    if _landlock_abi() < 1:
        pytest.skip("the kernel does not provide Landlock")


def _enable_sandbox(ats: ATS, origin_port: int) -> None:
    """Turn the sandbox on and proxy every request to the test origin.

    :param ats: Traffic Server instance to configure.
    :param origin_port: Port of the origin that serves cacheable objects.
    """

    ats.records.update({"proxy.config.sandbox.landlock": 1, "proxy.config.http.cache.required_headers": 0})
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin_port}/")


def test_sandbox_serves_and_caches(ats: ATS, curl: Curl, services: ServiceFactory) -> None:
    """With the sandbox on, Traffic Server still proxies and serves from its disk cache.

    :param ats: Traffic Server instance with the sandbox enabled.
    :param curl: Client honoring the selected test transport.
    :param services: Factory owning the origin server.
    """

    _require_sandbox_support(ats)
    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /object HTTP/1.1\r\nHost: *\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nCache-Control: max-age=300\r\nContent-Length: 6\r\n\r\n", "body": "cached"},
    )
    _enable_sandbox(ats, origin.port)
    origin.start()
    ats.start()

    for _ in range(2):
        result = curl.get(ats, "/object", options="--silent --show-error --include")
        assert result.returncode == 0, result.output
        assert "cached" in result.stdout

    # The second response came from the cache, which lives inside the sandbox.
    metric = ats.traffic_ctl("metric", "get", "proxy.process.http.cache_hit_fresh")
    assert metric.returncode == 0, metric.output
    assert metric.stdout.split()[-1] == "1", metric.output
    # The sandbox is applied before diags.log is opened, so its note goes to traffic.out.
    assert "sandbox: Landlock ABI" in ats.traffic_out.read_text(errors="replace")


@pytest.mark.parametrize("is_listed", [False, True], ids=["unlisted", "listed_in_read_paths"])
def test_sandbox_limits_plugin_loading(ats: ATS, uranium_test_runtime: TestRuntime, is_listed: bool) -> None:
    """A plugin outside the allowed directories loads only when read_paths lists its directory.

    :param ats: Traffic Server instance with the sandbox enabled.
    :param uranium_test_runtime: Session runtime describing the installed layout.
    :param is_listed: Whether the plugin's directory is added to read_paths.
    """

    _require_sandbox_support(ats)
    if not ats.plugin_exists("xdebug"):
        pytest.skip("the xdebug plugin is not built")

    # A copy in a directory of its own, so that none of the directories the
    # sandbox allows by default covers it.
    outside = ats.run_directory.parent / f"{ats.name}-outside"
    outside.mkdir(parents=True, exist_ok=True)
    plugin = outside / "xdebug.so"
    shutil.copy2(Path(uranium_test_runtime.layout["PLUGINDIR"]) / "xdebug.so", plugin)
    ats.chown_for_ats(outside)
    ats.records.update({"proxy.config.sandbox.landlock": 1})
    if is_listed:
        ats.records.update({"proxy.config.sandbox.read_paths": str(outside)})
    ats.plugin_config.add_line(f"{plugin} --enable=x-cache")

    if is_listed:
        ats.start()
        assert ats.is_running
    else:
        ats.expect_start_failure(rf"unable to load '{re.escape(str(plugin))}'.*Permission denied", return_code=70)
        ats.start()


def test_sandbox_refuses_to_start_without_support(ats: ATS) -> None:
    """With the sandbox on but no Landlock in the build or the kernel, Traffic Server refuses to start.

    :param ats: Traffic Server instance with the sandbox enabled.
    """

    if not ats.has_feature("TS_HAS_LANDLOCK"):
        expected = "this build has no Landlock support"
    elif _landlock_abi() < 1:
        expected = "the kernel does not support Landlock"
    else:
        pytest.skip("both the build and the kernel support Landlock")
    ats.records.update({"proxy.config.sandbox.landlock": 1})
    ats.expect_start_failure(expected, return_code=70)
    ats.start()
