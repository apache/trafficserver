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

import re
import time

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

GOOD_RULES = """\
cond %{SEND_RESPONSE_HDR_HOOK}
  rm-header /^x-amz-/
"""
BAD_RULES = """\
cond %{SEND_RESPONSE_HDR_HOOK}
  rm-header /(x-amz-/
"""
BAD_PATTERN_ERROR_MARKER = "rm-header pattern /(x-amz-/ does not compile"
HOST = "reload.example.com"


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create an origin whose response carries a header the rules remove.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {
            "headers": f"GET / HTTP/1.1\r\nHost: {HOST}\r\n\r\n",
            "body": ""
        },
        {
            "headers": "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Amz-Request-Id: abc\r\nConnection: close\r\n\r\n",
            "body": ""
        },
    )
    return origin


def assert_header_removed(*, _ats: ATS, _curl: Curl) -> None:
    """The live remap generation serves traffic and still strips the header.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    """

    result = _curl.get(_ats, headers={"Host": HOST}, options="--verbose")
    assert result.returncode == 0, result.output
    assert "200 OK" in result.stderr, result.stderr
    assert "x-amz-request-id" not in result.stderr.lower(), result.stderr


def reject_reload(*, _ats: ATS) -> None:
    """Reload and wait until ATS reports the reload failed.

    :param _ats: Test-local ats configured by the test.
    """

    token = "bad-rm-header-pattern"
    result = _ats.traffic_ctl("config", "reload", "--token", token)
    assert result.returncode == 0, result.output
    deadline = time.monotonic() + 15
    latest = ""
    while time.monotonic() < deadline:
        latest = _ats.traffic_ctl("config", "status", "--token", token).output
        # The summary line names every outcome, "failed" included, whatever
        # happened, so only the overall status in the header line tells a
        # rejected reload from an accepted one.
        status = re.search(r"Reload \[(\w+)\]", latest)
        if status and status.group(1) == "fail":
            return
        if status and status.group(1) in ("success", "timeout"):
            break
        time.sleep(0.1)
    raise AssertionError(f"Reload with a malformed rm-header pattern was not rejected:\n{latest}")


def test_header_rewrite_rm_header_bad_regex_reload(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A remap reload with a malformed rm-header pattern is rejected and the prior rules keep working.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    origin = configure_origin(services)
    ats = ats_factory.create("ts", enable_cache=False, disable_log_checks=True)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    ats.records.update({
        "proxy.config.diags.debug.enabled": 1,
        "proxy.config.diags.debug.tags": "header_rewrite",
    })
    ats.write_config_file("good_rules.conf", GOOD_RULES)
    ats.write_config_file("bad_rules.conf", BAD_RULES)
    ats.remap_config.add_line(f"map http://{HOST} http://127.0.0.1:{origin.port} @plugin=header_rewrite.so @pparam=good_rules.conf")

    origin.start()
    ats.start()
    assert_header_removed(_ats=ats, _curl=curl)

    ats.remap_config.path.write_text(
        f"map http://{HOST} http://127.0.0.1:{origin.port} @plugin=header_rewrite.so @pparam=bad_rules.conf\n")
    reject_reload(_ats=ats)
    assert_header_removed(_ats=ats, _curl=curl)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if BAD_PATTERN_ERROR_MARKER in ats.diags_log.read_text(errors="replace"):
            return
        time.sleep(0.1)
    raise AssertionError("The rejected reload did not log why the rm-header pattern was refused")
