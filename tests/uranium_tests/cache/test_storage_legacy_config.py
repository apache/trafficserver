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
"""Traffic Server's handling of the deprecated storage.config and volume.config.

A lone storage.config, with the volume.config beside it, is still read with a
deprecation warning. An upgrade can install the stock storage.yaml, a single
256M span, next to the operator's old files, so Traffic Server refuses to start
when both formats are present rather than guess which holds the cache disks.
"""

import re
from pathlib import Path

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl

DEPRECATION = "storage.config is in a deprecated format"

# One 512M span split between two volumes, so the volume metrics show that
# volume.config was read along with storage.config.
LEGACY_CONTENT = {
    "storage.config": "storage 536870912\n",
    "volume.config": "volume=1 scheme=http size=50%\nvolume=2 scheme=http size=50%\n",
}


def convert_command(ats: ATS) -> str:
    """The convert command ATS recommends for the legacy storage files.

    :param ats: Traffic Server instance whose configuration directory holds the files.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    paths = " ".join(f"'{ats.config_directory / name}'" for name in ("storage.config", "volume.config", "storage.yaml"))
    return f"traffic_ctl config convert storage {paths}"


def stage_legacy_files(ats: ATS, directory: Path, names: tuple[str, ...]) -> None:
    """Write legacy storage files and stage them into the ATS configuration directory.

    :param ats: ATS instance whose configuration directory receives the files.
    :param directory: Directory to write the files in before they are copied.
    :param names: Legacy file names to stage, each a key of ``LEGACY_CONTENT``.
    """

    for name in names:
        legacy = directory / name
        legacy.write_text(LEGACY_CONTENT[name])
        ats.copy_to_config(legacy)


def configure_cached_generator(ats: ATS) -> None:
    """Serve generator responses through the cache, with cache results in a response header.

    :param ats: ATS instance to configure.
    """

    ats.records.update({"proxy.config.http.wait_for_cache": 1})
    ats.plugin_config.add_line("xdebug.so --enable=x-cache")
    ats.remap_config.add_line("map / http://127.0.0.1/ @plugin=generator.so")


def metric_value(ats: ATS, metric: str) -> str:
    """Read one metric from a running ATS.

    :param ats: Running ATS process to query.
    :param metric: Metric name.
    :return: The metric's value as traffic_ctl prints it.
    """

    result = ats.traffic_ctl("metric", "get", metric)
    assert result.returncode == 0, result.output
    return result.stdout.split()[-1]


def x_cache(ats: ATS, curl: Curl, path: str) -> str:
    """Request a generator response and return the X-Cache value xdebug reports for it.

    :param ats: Running ATS process to query.
    :param curl: Curl command helper.
    :param path: Request path, which selects the generator response.
    :return: The X-Cache header value.
    """

    result = curl.run_for(
        ats, f"--silent --output /dev/null --dump-header - --header 'x-debug: x-cache' 'http://127.0.0.1:{ats.http_port}{path}'"
    )
    assert result.returncode == 0, result.output
    match = re.search(r"^x-cache: (\S+)", result.stdout, re.IGNORECASE | re.MULTILINE)
    assert match is not None, result.stdout
    return match.group(1)


@pytest.mark.parametrize(
    "legacy_files", (("storage.config",), ("volume.config",), ("storage.config", "volume.config")), ids=lambda f: "+".join(f)
)
def test_storage_legacy_and_yaml_conflict(ats_factory: ATSFactory, tmp_path: Path, legacy_files: tuple[str, ...]) -> None:
    """Either legacy storage file next to storage.yaml stops startup and names the convert command.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param tmp_path: Directory holding the legacy files staged into the config directory.
    :param legacy_files: Names of the legacy files staged into the config directory.
    """

    ats = ats_factory.create("ts", disable_log_checks=True)
    stage_legacy_files(ats, tmp_path, legacy_files)
    # The Emergency is all the console shows, so it must name the convert command.
    ats.expect_start_failure(
        rf"EMERGENCY: Refusing to start: found {len(legacy_files)} configuration file.*storage\.yaml both exist.*"
        + re.escape(convert_command(ats)),
        return_code=33,
    )
    ats.start()

    diags = ats.diags_log.read_text(errors="replace")
    for name in legacy_files:
        assert re.search(rf"{re.escape(name)} and \S*storage\.yaml both exist", diags), diags
    assert "Traffic Server is fully initialized" not in diags


def test_storage_legacy_files_read_alone(ats_factory: ATSFactory, curl: Curl, tmp_path: Path) -> None:
    """storage.config and volume.config are read and cached on when storage.yaml is absent.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    :param tmp_path: Directory holding the legacy files staged into the config directory.
    """

    ats = ats_factory.create("ts")
    ats.omit_config_file("storage.yaml")
    stage_legacy_files(ats, tmp_path, ("storage.config", "volume.config"))
    configure_cached_generator(ats)
    ats.start()

    assert metric_value(ats, "proxy.process.cache.span.online") == "1"
    assert metric_value(ats, "proxy.process.cache.volume_1.stripes") == "1"
    assert metric_value(ats, "proxy.process.cache.volume_2.stripes") == "1"
    path = "/cache/100/legacy-storage"
    assert x_cache(ats, curl, path) == "miss"
    assert x_cache(ats, curl, path) == "hit-fresh"

    diags = ats.diags_log.read_text(errors="replace")
    assert DEPRECATION in diags
    assert convert_command(ats) in diags
    # volume.config is read with storage.config, so it gets no warning of its own.
    assert "volume.config is in a deprecated format" not in diags


def test_storage_yaml_read_alone(ats_factory: ATSFactory, curl: Curl) -> None:
    """storage.yaml with no legacy storage file starts and caches without a deprecation warning.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param curl: Curl command helper.
    """

    ats = ats_factory.create("ts")
    configure_cached_generator(ats)
    ats.start()

    path = "/cache/100/yaml-storage"
    assert x_cache(ats, curl, path) == "miss"
    assert x_cache(ats, curl, path) == "hit-fresh"

    diags = ats.diags_log.read_text(errors="replace")
    assert "deprecated format" not in diags
