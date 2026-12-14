#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under the Apache
#  License, Version 2.0 (the "License"); you may not use this file except in
#  compliance with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.

import re

from tools.uranium.services import ATS, ATSFactory, Curl, ServiceFactory, wait_for_file_lines


def configure_ats(ats_factory: ATSFactory, name: str, origin_port: int, metadata: str) -> ATS:
    """Configure one body-factory instance.

    :param ats_factory: Factory for isolated ATS processes.
    :param name: Unique ATS process name.
    :param origin_port: Unused TCP port in the otherwise-valid remap rule.
    :param metadata: Complete ``body_factory.yaml`` contents.
    :return: Configured ATS process.
    """

    ats = ats_factory.create(name)
    ats.records.update(
        {
            "proxy.config.body_factory.enable_customizations": 1,
            "proxy.config.url_remap.remap_required": 1,
        }
    )
    ats.remap_config.add_line(f"map http://mapped.example.com http://127.0.0.1:{origin_port}")
    ats.write_body_factory_file("default/body_factory.yaml", metadata)
    return ats


def fetch_unmapped_headers(ats: ATS, *, _curl: Curl, accept_language: str | None = None) -> str:
    """Request an unmapped URL on a running ATS instance and return response headers.

    :param ats: Running ATS process to query.
    :param _curl: Test-local curl configured by the test.
    :param accept_language: Optional ``Accept-Language`` request header value.
    :return: Curl's response-header output.
    """

    headers = {"Host": "unmapped.example.com"}
    if accept_language is not None:
        headers["Accept-Language"] = accept_language
    result = _curl.get(
        ats,
        "/",
        headers=headers,
        options="--silent --show-error --dump-header - --output /dev/null",
    )
    assert result.returncode == 0, result.output
    assert "HTTP/1.1 404" in result.stdout
    return result.stdout


def test_body_factory_content_type(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The body-factory metadata controls the error response Content-Type.

    :param ats_factory: Factory for isolated ATS processes.
    :param services: Factory for supporting test services.
    :param curl: Curl command helper.
    """
    unused_port = services.allocate_port()
    _default = configure_ats(
        ats_factory,
        "ts-default",
        unused_port,
        "body_factory:\n  content_language: en\n  content_charset: utf-8\n",
    )
    _custom = configure_ats(
        ats_factory,
        "ts-custom",
        unused_port,
        "body_factory:\n  content_type: text/plain\n",
    )

    _default.start()
    default_headers = fetch_unmapped_headers(_default, _curl=curl)
    assert re.search(r"(?im)^Content-Type:\s*text/html\s*;\s*charset=utf-8\s*$", default_headers)

    _custom.start()
    custom_headers = fetch_unmapped_headers(_custom, _curl=curl)
    assert re.search(r"(?im)^Content-Type:\s*text/plain\s*$", custom_headers)


def test_body_factory_yaml_fallback_and_diagnostics(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Verify legacy fallback, precedence, unknown-key warning, and broken-YAML skip behavior.

    :param ats_factory: Factory for isolated ATS processes.
    :param services: Factory for supporting test services.
    :param curl: Curl command helper.
    """
    unused_port = services.allocate_port()
    ats = configure_ats(
        ats_factory,
        "ts-sets",
        unused_port,
        "body_factory:\n  content_language: en\n  content_type: text/x-fallback-default\n",
    )
    ats.records.update({"proxy.config.body_factory.enable_customizations": 2})

    # Unknown key: warn with key and filename, but still load the set.
    ats.write_body_factory_file(
        "de/body_factory.yaml",
        "body_factory:\n  content_langauge: de\n  content_type: text/unknown-de\n",
    )
    ats.write_body_factory_file("de/default", "German error\n")

    # Broken YAML: warn with filename and skip the set.
    ats.write_body_factory_file("bad/body_factory.yaml", "body_factory: [unterminated\n")
    ats.write_body_factory_file("bad/default", "Broken error\n")

    # Unusable YAML path (directory): warn with filename and skip.
    ats.write_body_factory_file("ymldir/body_factory.yaml/placeholder", "")
    ats.write_body_factory_file("ymldir/default", "Directory YAML error\n")

    ats.start()

    assert re.search(
        r"(?im)^Content-Type:\s*text/unknown-de\s*$",
        fetch_unmapped_headers(ats, _curl=curl, accept_language="de"),
    )

    for skipped in ("bad", "ymldir"):
        skipped_headers = fetch_unmapped_headers(ats, _curl=curl, accept_language=skipped)
        assert re.search(r"(?im)^Content-Type:\s*text/x-fallback-default\s*$", skipped_headers)

    diags = wait_for_file_lines(ats.diags_log, r"Not loading body_factory templates", 2)
    assert re.search(r"WARNING:.*content_langauge.*de/body_factory\.yaml", diags), diags
    assert re.search(r"WARNING:.*bad/body_factory\.yaml", diags), diags
    assert re.search(r"WARNING:.*Invalid body_factory\.yaml in .*bad.*Not loading body_factory templates", diags), diags
    assert re.search(r"WARNING:.*ymldir/body_factory\.yaml", diags), diags


def test_legacy_body_factory_info_stops_server(
    ats_factory: ATSFactory,
    services: Services,
) -> None:
    """Any .body_factory_info in a template set must log Emergency and stop traffic_server.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for supporting test services.
    """
    unused_port = services.allocate_port()
    ats = configure_ats(
        ats_factory,
        "ts-legacy-stop",
        unused_port,
        "body_factory:\n  content_language: en\n  content_type: text/x-fallback-default\n",
    )
    ats.records.update({"proxy.config.body_factory.enable_customizations": 2})
    ats.write_body_factory_file("es/.body_factory_info", "Content-Language: es\nContent-Type: text/legacy-es\n")
    ats.write_body_factory_file("es/default", "Spanish error\n")

    ats.expect_start_failure(r"EMERGENCY: .*es/\.body_factory_info.*traffic_ctl config convert body_factory")
