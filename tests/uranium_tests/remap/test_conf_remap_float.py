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

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, ServiceFactory, wait_for_file_lines, wait_for_metric


def configure_ats(ats_factory: ATSFactory) -> ATS:
    """Configure classic remap syntax with the float override file.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    if not ats.plugin_exists("conf_remap.so"):
        pytest.skip("conf_remap.so is required")
    ats.write_config_file(
        "conf_remap.yaml",
        "records:\n  http:\n    background_fill_completed_threshold: !!float '0.5'\n",
    )
    ats.remap_config.add_line(
        "map http://cdn.example.com/ http://origin.example.com/ "
        f"@plugin=conf_remap.so @pparam={ats.config_directory}/conf_remap.yaml"
    )
    return ats


def test_conf_remap_float(ats_factory: ATSFactory) -> None:
    """conf_remap accepts a YAML float record with classic remap syntax.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    _ats = configure_ats(ats_factory)

    _ats.start()
    result = _ats.traffic_ctl("config", "describe", "proxy.config.http.background_fill_completed_threshold")
    assert result.returncode == 0, result.output


@pytest.mark.parametrize("use_yaml", [False, True], ids=["inline", "yaml"])
def test_conf_remap_float_reaches_transaction(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, use_yaml: bool
) -> None:
    """A float override is the value the transaction computes with.

    The heuristic freshness debug line prints the transaction's
    heuristic_lm_factor. It is logged when a cached object without explicit
    lifetime is looked up, so the second request exposes the value conf_remap
    handed to the transaction.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param use_yaml: Set the override from a conf_remap YAML file instead of an inline parameter.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /heuristic HTTP/1.1\r\nHost: www.example.com\r\n\r\n", "body": ""},
        {
            "headers": "HTTP/1.1 200 OK\r\n"
            "Date: Sat, 01 Jan 2022 00:01:40 GMT\r\n"
            "Last-Modified: Sat, 01 Jan 2022 00:00:00 GMT\r\n"
            "Content-Length: 4\r\n\r\n",
            "body": "body",
        },
    )
    ats = ats_factory.create("ts")
    if not ats.plugin_exists("conf_remap.so"):
        pytest.skip("conf_remap.so is required")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_match",
            "proxy.config.http.cache.required_headers": 0,
        }
    )
    parameter = "proxy.config.http.cache.heuristic_lm_factor=0.5"
    if use_yaml:
        ats.write_config_file(
            "conf_remap.yaml",
            "records:\n  http:\n    cache:\n      heuristic_lm_factor: !!float '0.5'\n",
        )
        parameter = f"{ats.config_directory}/conf_remap.yaml"
    ats.remap_config.add_line(
        f"map http://www.example.com/ http://127.0.0.1:{origin.port}/ @plugin=conf_remap.so @pparam={parameter}"
    )

    origin.start()
    ats.start()
    fill = curl.get(ats, "/heuristic", headers={"Host": "www.example.com"}, options="--fail")
    assert fill.returncode == 0, fill.output
    assert fill.stdout == "body", fill.output
    wait_for_metric(ats, "proxy.process.cache.write.success", 1)

    lookup = curl.get(ats, "/heuristic", headers={"Host": "www.example.com"}, options="--fail")
    assert lookup.returncode == 0, lookup.output
    assert lookup.stdout == "body", lookup.output
    wait_for_file_lines(ats.traffic_out, r"time_since_last_modify=100, f=0\.5, freshness_limit = 50\b", 1)
