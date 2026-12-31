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

import os
import time
from pathlib import Path

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory, wait_for_file_lines

# Two 128M volumes, so a hosting rule and the default can name different ones.
STORAGE_YAML = """cache:
  spans:
    - name: disk.0
      path: storage
      size: 512M
  volumes:
    - id: 1
      size: 128M
    - id: 2
      size: 128M
"""

# The remap target makes 127.0.0.1 the host name that volume selection sees.
ORIGIN_HOST = "127.0.0.1"

PATHS = ("/first", "/second", "/third", "/fourth")


def hosting_yaml(rule_volume: int) -> str:
    """Return a hosting.yaml that sends the origin to @a rule_volume and everything else to volume 1.

    :param rule_volume: Volume id for the origin's rule.
    """

    return f"""hosting:
  default:
    volumes: [1]
  rules:
    - hostname: {ORIGIN_HOST}
      volumes: [{rule_volume}]
"""


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create an origin with one cacheable response per request path.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    for path in PATHS:
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: {ORIGIN_HOST}\r\n\r\n"},
            {
                "headers": "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nCache-Control: max-age=300\r\nConnection: close\r\n\r\n",
                "body": "ok",
            },
        )
    return origin


def configure_ats(ats_factory: ATSFactory, origin: OriginServer, hosting: str) -> ATS:
    """Create a caching ATS with two volumes and the given hosting.yaml.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Origin the remap rule targets.
    :param hosting: hosting.yaml content.
    """

    ats = ats_factory.create("ats")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "cache_hosting",
        }
    )
    ats.storage_config.add_lines(STORAGE_YAML)
    ats.hosting_config.add_lines(hosting)
    ats.remap_config.add_line(f"map / http://{ORIGIN_HOST}:{origin.port}")
    return ats


def selected_volume_count(ats: ATS, volume: int) -> int:
    """Return how many cache lookups for the origin used @a volume so far.

    :param ats: Traffic Server whose traffic.out, where debug lines go, is read.
    :param volume: Volume id to count.
    """

    lines = ats.traffic_out.read_text(errors="replace").splitlines()
    return sum(1 for line in lines if f"Cache volume selected: {volume} " in line and f"hostname='{ORIGIN_HOST}'" in line)


def request(ats: ATS, curl: Curl, path: str) -> None:
    """Fetch @a path through ATS.

    :param ats: Traffic Server that receives the request.
    :param curl: Client used for the request.
    :param path: Request path.
    """

    result = curl.get(ats, path, options="--silent --output /dev/null --write-out '%{http_code}'")
    assert result.returncode == 0, result.output
    assert result.stdout == "200", result.output


def replace_config_file(ats: ATS, content: str, name: str = "hosting.yaml") -> None:
    """Write a file in the configuration directory with an mtime the reload will notice.

    :param ats: Traffic Server whose configuration directory holds the file.
    :param content: Complete file contents.
    :param name: Name of the file in the configuration directory.
    """

    path = ats.config_directory / name
    path.write_text(content)
    mtime = max(int(path.stat().st_mtime), int(time.time())) + 2
    os.utime(path, (mtime, mtime))
    ats.chown_for_ats(ats.config_directory)


def test_hosting_yaml_selects_volumes_and_survives_bad_reload(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A hosting.yaml rule picks the origin's volume, and a bad reload keeps the loaded rules.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, hosting_yaml(rule_volume=2))
    curl = Curl(ats_factory.run_directory)
    ats.allow_errors(r"hosting\.yaml failed to load")

    origin.start()
    ats.start()

    request(ats, curl, PATHS[0])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)
    assert selected_volume_count(ats, 1) == 0

    # Volume 9 is not in storage.yaml, so the reload fails and the volume 2 rule stays in effect.
    replace_config_file(ats, hosting_yaml(rule_volume=9))
    ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    wait_for_file_lines(
        ats.diags_log, r"hosting\.yaml failed to load: rule for '127\.0\.0\.1' at line 5: volume 9 is not configured", 1, timeout=15
    )
    before = selected_volume_count(ats, 2)
    request(ats, curl, PATHS[1])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", before + 1, timeout=15)

    # A valid reload takes effect.
    replace_config_file(ats, hosting_yaml(rule_volume=1))
    result = ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    assert result.returncode == 0, result.output
    request(ats, curl, PATHS[2])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 1 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)


def test_invalid_hosting_yaml_stops_startup(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """traffic_server refuses to start with a hosting.yaml that names an unconfigured volume.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, hosting_yaml(rule_volume=9))
    ats.expect_start_failure(r"hosting\.yaml is invalid; fix it and restart traffic_server", (33, 70))
    ats.start()


# The legacy-format equivalent of hosting_yaml(rule_volume=2).
LEGACY_HOSTING = f"hostname={ORIGIN_HOST} volume=2\nhostname=* volume=1\n"
DEPRECATION = "is in a deprecated format"


def convert_command(ats: ATS, legacy_name: str, yaml_name: str) -> str:
    """The convert command ATS recommends for a legacy hosting file.

    :param ats: Traffic Server whose configuration directory holds the files.
    :param legacy_name: Name of the legacy file in the configuration directory.
    :param yaml_name: Name of the YAML file to convert it into.
    :return: The traffic_ctl command line, with each path shell-quoted.
    """

    return f"traffic_ctl config convert hosting '{ats.config_directory / legacy_name}' '{ats.config_directory / yaml_name}'"


def test_hosting_legacy_file_read_alone(ats_factory: ATSFactory, services: ServiceFactory, tmp_path: Path) -> None:
    """A lone hosting.config is read, with a deprecation warning, and its rules pick the volume.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, "")
    # Point ATS at a YAML file that does not exist, leaving hosting.config as the only hosting file.
    ats.records.update({"proxy.config.cache.hosting_filename": "absent_hosting.yaml"})
    legacy = tmp_path / "hosting.config"
    legacy.write_text(LEGACY_HOSTING)
    ats.copy_to_config(legacy)
    curl = Curl(ats_factory.run_directory)

    origin.start()
    ats.start()

    request(ats, curl, PATHS[0])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)
    diags = ats.diags_log.read_text(errors="replace")
    assert f"hosting.config {DEPRECATION}" in diags
    assert convert_command(ats, "hosting.config", "absent_hosting.yaml") in diags


def test_hosting_record_names_legacy_file(ats_factory: ATSFactory, services: ServiceFactory, tmp_path: Path) -> None:
    """A hosting filename record that names a .config file is read as a legacy file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, "")
    ats.records.update({"proxy.config.cache.hosting_filename": "custom_hosting.config"})
    legacy = tmp_path / "custom_hosting.config"
    legacy.write_text(LEGACY_HOSTING)
    ats.copy_to_config(legacy)
    curl = Curl(ats_factory.run_directory)

    origin.start()
    ats.start()

    request(ats, curl, PATHS[0])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)
    diags = ats.diags_log.read_text(errors="replace")
    assert f"custom_hosting.config {DEPRECATION}" in diags
    assert convert_command(ats, "custom_hosting.config", "custom_hosting.yaml") in diags
    assert f"then set proxy.config.cache.hosting_filename to {ats.config_directory / 'custom_hosting.yaml'}" in diags


def test_hosting_yaml_appears_after_startup(ats_factory: ATSFactory, services: ServiceFactory, tmp_path: Path) -> None:
    """A YAML file created beside a lone hosting.config fails the reload and keeps the volume assignments.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param tmp_path: Directory holding the legacy file staged into the config directory.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, "")
    ats.records.update({"proxy.config.cache.hosting_filename": "absent_hosting.yaml"})
    legacy = tmp_path / "hosting.config"
    legacy.write_text(LEGACY_HOSTING)
    ats.copy_to_config(legacy)
    ats.allow_errors(r"absent_hosting\.yaml failed to load")
    curl = Curl(ats_factory.run_directory)

    origin.start()
    ats.start()
    request(ats, curl, PATHS[0])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)

    # A YAML file that would send the origin to volume 1 makes the pair ambiguous.
    replace_config_file(ats, hosting_yaml(rule_volume=1), "absent_hosting.yaml")
    ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    wait_for_file_lines(ats.diags_log, r"absent_hosting\.yaml failed to load: .*both exist", 1, timeout=15)
    diags = ats.diags_log.read_text(errors="replace")
    assert convert_command(ats, "hosting.config", "absent_hosting.yaml") in diags

    before = selected_volume_count(ats, 2)
    request(ats, curl, PATHS[1])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", before + 1, timeout=15)
    assert selected_volume_count(ats, 1) == 0


def test_hosting_legacy_file_appears_after_startup(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A hosting.config created beside hosting.yaml fails the reload and keeps the volume assignments.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, hosting_yaml(rule_volume=2))
    ats.allow_errors(r"hosting\.yaml failed to load")
    curl = Curl(ats_factory.run_directory)

    origin.start()
    ats.start()
    request(ats, curl, PATHS[0])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", 1, timeout=15)

    # hosting.config is watched, so its appearance alone triggers the hosting reload.
    replace_config_file(ats, f"hostname={ORIGIN_HOST} volume=1\nhostname=* volume=1\n", "hosting.config")
    ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    wait_for_file_lines(ats.diags_log, r"hosting\.yaml failed to load: .*both exist", 1, timeout=15)
    diags = ats.diags_log.read_text(errors="replace")
    assert convert_command(ats, "hosting.config", "hosting.yaml") in diags

    before = selected_volume_count(ats, 2)
    request(ats, curl, PATHS[1])
    wait_for_file_lines(ats.traffic_out, rf"Cache volume selected: 2 .*hostname='{ORIGIN_HOST}'", before + 1, timeout=15)
    assert selected_volume_count(ats, 1) == 0
