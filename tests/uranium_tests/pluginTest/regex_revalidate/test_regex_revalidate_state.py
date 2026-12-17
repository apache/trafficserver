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

from pathlib import Path
import re
import time

import pytest

from tools.uranium.services import ATS, ATSFactory, OriginServer, ServiceFactory, wait_for_file_lines


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the origin referenced by remap.config.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("server")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: www.example.com\r\n\r\n"},
        {
            "headers": "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: max-age=300\r\n\r\n",
            "body": "xxx",
        },
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer, _rules: str, _state: str) -> ATS:
    """Configure the plugin with a rule file and an initial state file.

    :param _origin: Test-local origin configured by the test.
    :param _rules: Contents of the plugin's rule file.
    :param _state: Contents of the state file present at startup.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    if not ats.plugin_exists("regex_revalidate.so"):
        pytest.skip("regex_revalidate.so is not installed")
    state_path = ats.runtime_directory / "reval.state"
    ats.plugin_config.add_line(f"regex_revalidate.so -d -c reval.conf -l reval.log -f {state_path}")
    ats.write_config_file("reval.conf", _rules)
    ats.write_runtime_file("reval.state", _state)
    ats.remap_config.add_line(f"map http://ats/ http://127.0.0.1:{_origin.port}")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "regex_revalidate",
            "proxy.config.http.wait_for_cache": 1,
        }
    )
    return ats


def check_merged_state(*, _path0_expiry: int, _path1_epoch: int, _path1_expiry: int, _state_path: Path) -> None:
    """Verify only configured rules survive and their epoch data merges.

    :param _path0_expiry: Test-local path0 expiry configured by the test.
    :param _path1_epoch: Test-local path1 epoch configured by the test.
    :param _path1_expiry: Test-local path1 expiry configured by the test.
    :param _state_path: Test-local state path configured by the test.
    """

    content = wait_for_file_lines(_state_path, r"^path0 ", 1)
    lines = content.splitlines()
    assert len(lines) == 2, content
    assert re.fullmatch(rf"path0 \d+ {_path0_expiry} STALE", lines[0]), content
    assert lines[1] == f"path1 {_path1_epoch} {_path1_expiry} MISS"


@pytest.mark.parametrize(
    "expiry_base",
    (
        pytest.param(None, id="now"),
        # 2100-01-01 UTC: rule times past 2038-01-19 do not fit in a 32-bit int.
        pytest.param(4102444800, id="past_2038"),
    ),
)
def test_regex_revalidate_state(ats_factory: ATSFactory, services: ServiceFactory, expiry_base: int | None) -> None:
    """regex_revalidate merges persisted epochs for matching startup rules.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param expiry_base: Epoch seconds the rule expiries and persisted epoch are relative to; None means now.
    """
    _base = int(time.time()) if expiry_base is None else expiry_base
    _path0_expiry = _base + 90
    _path1_epoch = _base - 50
    _path1_expiry = _base + 600
    _origin = configure_origin(services)
    _ats = configure_ats(
        ats_factory,
        _origin=_origin,
        _rules=f"path0 {_path0_expiry} STALE\npath1 {_path1_expiry} MISS\n",
        _state=f"path1 {_path1_epoch} {_path1_expiry} MISS\ndummy {_path1_epoch} {_path1_expiry} MISS\n",
    )
    _state_path = _ats.runtime_directory / "reval.state"

    _origin.start()
    _ats.start()
    check_merged_state(_path0_expiry=_path0_expiry, _path1_epoch=_path1_epoch, _path1_expiry=_path1_expiry, _state_path=_state_path)


def test_regex_revalidate_state_rejects_overflow(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Times too large for time_t skip their line without stopping the load.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    _start = int(time.time())
    _overflow = "99999999999999999999"
    _path0_epoch = _start - 50
    _path0_expiry = _start + 90
    _path1_expiry = _start + 600
    _origin = configure_origin(services)
    _ats = configure_ats(
        ats_factory,
        _origin=_origin,
        _rules=f"path0 {_path0_expiry} STALE\npath1 {_path1_expiry} MISS\npath2 {_overflow} STALE\n",
        # The bad line comes first so the good one after it shows the load goes on.
        _state=f"path1 {_overflow} {_path1_expiry} MISS\npath0 {_path0_epoch} {_path0_expiry} STALE\n",
    )
    _state_path = _ats.runtime_directory / "reval.state"

    _origin.start()
    _ats.start()
    # The seeded file already has a path1 line, so wait for the one the plugin writes.
    content = wait_for_file_lines(_state_path, rf"^path1 (?!{_overflow} )", 1)
    _end = int(time.time())
    lines = content.splitlines()
    assert len(lines) == 2, content
    assert lines[0] == f"path0 {_path0_epoch} {_path0_expiry} STALE", content
    path1 = re.fullmatch(rf"path1 (-?\d+) {_path1_expiry} MISS", lines[1])
    assert path1, content
    # A parse that wraps or saturates the bad epoch instead of skipping the line falls outside this window.
    assert _start <= int(path1[1]) <= _end, content
    wait_for_file_lines(_ats.traffic_out, rf"Invalid rule expiry '{_overflow}'", 1)
