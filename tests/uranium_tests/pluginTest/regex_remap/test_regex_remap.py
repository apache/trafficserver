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
"""Verify regex_remap matching and compiled-rule generation sharing."""

import json
import shlex
import os
import re
import time
from typing import Any

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, DNSServer, OriginServer, ServiceFactory, wait_for_file_lines

REGEX_REMAP_UPDATED_RULE = "^/cache-generation$ https://updated.example/ @status=302"

# A query long enough to exhaust the 1 MiB per thread JIT stack on the redirect rule, which
# backtracks once per subject character. Measured on arm64 with PCRE2 10.47 and on x86_64
# with PCRE2 10.49, 43,672 characters after "action=newsfed;" match and 43,673 return -46
# on both. The ceiling is a 65,535 byte request line, request_line_max_size's default and
# the length a debug build asserts on in http_parser_parse_req, so 64,000 sits near the top
# of the window. Below the threshold the rule matches and redirects, and the JIT half of
# this check fails.
JIT_STACK_EXHAUSTING_QUERY_LENGTH = 64000

# The error the exhaustion check expects on a JIT build, where PCRE2 reports the stack bound as -46.
# It is the per-match debug line: the diags.log error is throttled, so an earlier match error can
# suppress it.
ALPHA_BRAVO_RESOURCE_ERROR = r'\(regex_remap\) Regex match error -46 .* from "\^/alpha/bravo/'

REGEX_REMAP_ORIGINAL_RULES = (
    "# regex_remap configuration",
    "^/alpha/bravo/[?]((?!action=(newsfeed|calendar|contacts|notepad)).)*$ https://redirect.com/ @status=301",
    "^/match_limit/(a+)+$ https://redirect.com/ @status=301",
)


def load_transactions(*, _services: ServiceFactory) -> list[dict[str, Any]]:
    """Load the three historical request values used by the regression.

    :param _services: Test-local services configured by the test.
    """

    replay = json.loads(_services.resolve_path("replay/yts-2819.replay.json").read_text())
    return list(replay["sessions"][0]["transactions"])


def configure_server(*, _services: ServiceFactory, _transactions: list[dict[str, Any]]) -> OriginServer:
    """Create an origin keyed by the transaction UUID header.

    :param _services: Test-local services configured by the test.
    :param _transactions: Test-local transactions configured by the test.
    """

    origin = _services.origin("origin", lookup_key="{%uuid}")
    for transaction in _transactions:
        request = transaction["client-request"]
        response = transaction["server-response"]
        uuid = request["headers"]["fields"][1][1]
        response_uuid = response["headers"]["fields"][1][1]
        origin.add_response(
            {"headers": f"GET / HTTP/1.1\r\nHost: example.one\r\nuuid: {uuid}\r\n\r\n"},
            {
                "headers": (
                    f"HTTP/1.1 {response['status']} {response['reason']}\r\n"
                    f"uuid: {response_uuid}\r\nContent-Length: 6128\r\nConnection: close\r\n\r\n"
                ),
                "body": "x" * 6128,
            },
        )
    return origin


def configure_dns(*, _services: ServiceFactory) -> DNSServer:
    """Resolve fallback remap destinations locally.

    :param _services: Test-local services configured by the test.
    """

    return _services.dns("dns", default="127.0.0.1")


def configure_ats(ats_factory: ATSFactory, *, _dns: DNSServer, _origin: OriginServer) -> ATS:
    """Configure shared and isolated regex rule files.

    :param _dns: Test-local dns configured by the test.
    :param _origin: Test-local origin configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ats", enable_cache=False)
    if not ats.plugin_exists("regex_remap.so"):
        pytest.skip("regex_remap.so is not installed")
    ats.allow_errors(
        r'ERROR: \[regex_remap\] Bad regular expression result '
        r'(?:-46 .* from "\^/alpha/bravo/|-47 .* from "\^/match_limit/)'
    )
    ats.write_config_file("regex_remap.conf", "\n".join(REGEX_REMAP_ORIGINAL_RULES) + "\n")
    ats.write_config_file(
        "regex_remap2.conf",
        (
            "# second regex_remap configuration\n"
            "^/alpha/bravo/[?]((?!action=(newsfeed|calendar|contacts|notepad)).)*$ "
            f"http://127.0.0.1:{_origin.port}\n"
        ),
    )
    ats.remap_config.add_lines(
        (
            f"map http://example.one/ http://127.0.0.1:{_origin.port}/ @plugin=regex_remap.so @pparam=regex_remap.conf",
            f"map http://example.two/ http://127.0.0.1:{_origin.port}/ "
            "@plugin=regex_remap.so @pparam=regex_remap.conf @pparam=pristine",
            "map http://example.three/ http://wrong.com/ @plugin=regex_remap.so @pparam=regex_remap2.conf @pparam=pristine",
        )
    )
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|regex_remap",
            "proxy.config.dns.nameservers": f"127.0.0.1:{_dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            # Room for the JIT stack exhaustion request. request_line_max_size keeps its
            # 65,535 default: a debug build asserts in http_parser_parse_req on a request
            # line of 65,535 bytes or more before that limit is checked.
            "proxy.config.http.request_header_max_size": 131072,
        }
    )
    return ats


def _request(url: str, uuid: str | None = None, *, _ats: ATS, _curl: Curl) -> str:
    """Issue one proxied request and return response headers.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    :param url: Url used by this test step.
    :param uuid: Uuid used by this test step.
    """

    arguments = [
        "--silent",
        "--dump-header",
        "-",
        "--output",
        "/dev/null",
        "--proxy",
        f"http://127.0.0.1:{_ats.http_port}",
    ]
    if uuid is not None:
        arguments.extend(("--header", f"uuid: {uuid}"))
    arguments.append(url)
    result = _curl.run_for(
        _ats,
        shlex.join(arguments),
    )
    assert result.returncode == 0, result.output
    return result.stdout


def run_matching_checks(*, _ats: ATS, _curl: Curl, _transactions: list[dict[str, Any]]) -> None:
    """Verify smoke, redirect, pristine remap, and match-limit behavior.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    :param _transactions: Test-local transactions configured by the test.
    """

    smoke, long_match, short_match = _transactions
    output = _request(smoke["client-request"]["url"], "smoke", _ats=_ats, _curl=_curl)
    assert "HTTP/1.1 200 OK" in output and "uuid: smoke" in output
    path = "/alpha/bravo/?action=newsfed;param0001=00003E;param0002=00004E;param0003=00005E"
    output = _request(f"http://example.two{path}", _ats=_ats, _curl=_curl)
    assert "HTTP/1.1 301 Redirect" in output and "Location: https://redirect.com/" in output
    output = _request(f"http://example.three{path}", "smoke", _ats=_ats, _curl=_curl)
    assert "HTTP/1.1 200 OK" in output and "Content-Length: 6128" in output
    # The shared 1 MiB JIT stack lets the historical 3 KB URL match.
    output = _request(
        long_match["client-request"]["url"], long_match["client-request"]["headers"]["fields"][1][1], _ats=_ats, _curl=_curl
    )
    assert "HTTP/1.1 301 Redirect" in output and "Location: https://redirect.com/" in output
    output = _request(
        short_match["client-request"]["url"], short_match["client-request"]["headers"]["fields"][1][1], _ats=_ats, _curl=_curl
    )
    assert "HTTP/1.1 200 OK" in output and "uuid: 180" in output
    wait_for_file_lines(_ats.diags_log, r"ERROR: .regex_remap. Bad regular expression result -47", 1)
    wait_for_file_lines(_ats.traffic_out, r"\(regex_remap\) Regex match error -47", 1)
    run_jit_stack_exhaustion_check(_ats=_ats, _curl=_curl)


def run_jit_stack_exhaustion_check(*, _ats: ATS, _curl: Curl) -> None:
    """Verify a query past the JIT stack bound is handled without crashing ATS.

    On a JIT build the rule fails with the stack limit error and the request
    falls through to the origin. The interpreter keeps its backtracking frames
    on the heap, so without a JIT the rule matches and redirects. Each engine's
    outcome is asserted, so a ``TS_HAS_PCRE2_JIT`` that does not describe the
    PCRE2 ATS runs on fails this check.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    """

    errors_before = len(re.findall(ALPHA_BRAVO_RESOURCE_ERROR, _ats.traffic_out.read_text(errors="replace"), re.MULTILINE))
    query = "action=newsfed;" + "x" * JIT_STACK_EXHAUSTING_QUERY_LENGTH
    output = _request(f"http://example.one/alpha/bravo/?{query}", "180", _ats=_ats, _curl=_curl)
    if not _ats.has_feature("TS_HAS_PCRE2_JIT"):
        assert "HTTP/1.1 301 Redirect" in output and "Location: https://redirect.com/" in output, output
        return
    assert "HTTP/1.1 200 OK" in output and "uuid: 180" in output, output
    assert "Location: https://redirect.com/" not in output, output
    wait_for_file_lines(_ats.traffic_out, ALPHA_BRAVO_RESOURCE_ERROR, errors_before + 1)


def reload_rules(*, _ats: ATS) -> None:
    """Install a new shared generation and reload remap.config.

    :param _ats: Test-local ats configured by the test.
    """

    rules_path = _ats.config_directory / "regex_remap.conf"
    rules_path.write_text("\n".join((REGEX_REMAP_UPDATED_RULE, *REGEX_REMAP_ORIGINAL_RULES)) + "\n")
    remap_path = _ats.config_directory / "remap.config"
    timestamp = max(
        int(time.time()) + 2,
        int(rules_path.stat().st_mtime) + 2,
        int(remap_path.stat().st_mtime) + 2,
    )
    os.utime(rules_path, (timestamp, timestamp))
    os.utime(remap_path, (timestamp, timestamp))
    result = _ats.traffic_ctl("config", "reload", "-m", "-T", "30s")
    assert result.returncode == 0, result.output
    wait_for_file_lines(_ats.traffic_out, "Reusing cached regular expressions from", 3, timeout=15)


def run_generation_checks(*, _ats: ATS, _curl: Curl) -> None:
    """Verify shared mappings and exact compiled generation counts.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    """

    for host in ("example.one", "example.two"):
        output = _request(f"http://{host}/cache-generation", _ats=_ats, _curl=_curl)
        assert "HTTP/1.1 302" in output and "Location: https://updated.example/" in output
    output = _request("http://example.three/cache-generation", _ats=_ats, _curl=_curl)
    assert "HTTP/1.1 302" not in output and "Location: https://updated.example/" not in output
    log = _ats.traffic_out.read_text(errors="replace")
    assert log.count("Cached regular expressions from") == 3
    assert log.count("Reusing cached regular expressions from") == 3
    assert log.count("Compiling regex:") == 6
    cached_lines = [line for line in log.splitlines() if "Cached regular expressions from" in line]
    assert sum("/regex_remap.conf" in line for line in cached_lines) == 2
    assert sum("/regex_remap2.conf" in line for line in cached_lines) == 1
    reused_lines = [line for line in log.splitlines() if "Reusing cached regular expressions from" in line]
    assert sum("/regex_remap.conf" in line for line in reused_lines) == 2
    assert sum("/regex_remap2.conf" in line for line in reused_lines) == 1


def test_regex_remap(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """regex_remap shares compiled rules and isolates distinct files.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """
    _transactions = load_transactions(_services=services)
    _origin = configure_server(_services=services, _transactions=_transactions)
    _dns = configure_dns(_services=services)
    _ats = configure_ats(ats_factory, _dns=_dns, _origin=_origin)
    _curl = Curl(ats_factory.run_directory)

    _origin.start()
    _dns.start()
    _ats.start()
    run_matching_checks(_ats=_ats, _curl=_curl, _transactions=_transactions)
    reload_rules(_ats=_ats)
    run_generation_checks(_ats=_ats, _curl=_curl)
    _ats.stop()
    log = _ats.diags_log.read_text(errors="replace")
    match_limit_error = r'\[regex_remap\] Bad regular expression result -47 .* from "\^/match_limit/'
    alpha_bravo_error = r'\[regex_remap\] Bad regular expression result -46 .* from "\^/alpha/bravo/'
    assert not re.search(rf"ERROR: (?!{match_limit_error}|{alpha_bravo_error})", log), log
    assert not re.search(r"FATAL:|Unrecognized configuration value", log), log


def test_regex_remap_crlf_blank_lines(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """regex_remap successfully loads rules from CRLF files with blank lines."""
    _origin = configure_server(_services=services, _transactions=load_transactions(_services=services))
    _dns = configure_dns(_services=services)
    ats = ats_factory.create("ats-crlf", enable_cache=False)
    if not ats.plugin_exists("regex_remap.so"):
        pytest.skip("regex_remap.so is not installed")
    crlf_content = "^/ http://example.test/ @status=302\r\n\r\n^/alpha/bravo/.*$ http://127.0.0.1\r\n"
    ats.write_config_file("regex_remap_crlf.conf", crlf_content)
    ats.remap_config.add_line(
        f"map http://crlf.example.com/ http://127.0.0.1:{_origin.port}/ @plugin=regex_remap.so @pparam=regex_remap_crlf.conf"
    )
    _curl = Curl(ats_factory.run_directory)
    _origin.start()
    _dns.start()
    ats.start()
    output = _request("http://crlf.example.com/", _ats=ats, _curl=_curl)
    assert "HTTP/1.1 302" in output and "Location: http://example.test/" in output
    diags = (ats.diags_log.read_text(errors="replace") if ats.diags_log.exists() else "") + (
        ats.traffic_out.read_text(errors="replace") if ats.traffic_out.exists() else ""
    )
    assert "Traffic Server is fully initialized" in diags


def test_regex_remap_trailing_comments(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Trailing # comments after substitution or options do not break valid rules."""
    _origin = services.origin("origin", lookup_key="{PATH}")
    _origin.add_response(
        {"headers": "GET /rewritten HTTP/1.1\r\nHost: example.test\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nX-Rewritten: yes\r\nContent-Length: 0\r\n\r\n"},
    )
    ats = ats_factory.create("ats-trailing-comments", enable_cache=False)
    if not ats.plugin_exists("regex_remap.so"):
        pytest.skip("regex_remap.so is not installed")
    rules = (
        "^/with-opt$ http://example.test/with-opt @status=302 # ordinary comment\n"
        f"^/no-opt$ http://127.0.0.1:{_origin.port}/rewritten # ordinary comment\n"
    )
    ats.write_config_file("regex_remap_comments.conf", rules)
    ats.remap_config.add_line(
        f"map http://comments.example.com/ http://127.0.0.1:{_origin.port}/ "
        "@plugin=regex_remap.so @pparam=regex_remap_comments.conf"
    )
    _curl = Curl(ats_factory.run_directory)
    _origin.start()
    ats.start()
    with_opt = _request("http://comments.example.com/with-opt", _ats=ats, _curl=_curl)
    assert "HTTP/1.1 302" in with_opt and "Location: http://example.test/with-opt" in with_opt
    no_opt = _request("http://comments.example.com/no-opt", _ats=ats, _curl=_curl)
    assert "HTTP/1.1 200 OK" in no_opt and "X-Rewritten: yes" in no_opt
    diags = (ats.diags_log.read_text(errors="replace") if ats.diags_log.exists() else "") + (
        ats.traffic_out.read_text(errors="replace") if ats.traffic_out.exists() else ""
    )
    assert "Traffic Server is fully initialized" in diags


def test_regex_remap_boolean_options(ats_factory: ATSFactory) -> None:
    """Verify case matching and substitution with bare and explicit boolean options."""
    ats = ats_factory.create("ats-boolean-options", enable_cache=False)
    if not ats.plugin_exists("regex_remap.so"):
        pytest.skip("regex_remap.so is not installed")
    ats.write_config_file(
        "flags.conf",
        "^/case/(.*)$ http://result.test/sensitive/$1 @caseless=1 @caseless=0 @lowercase_substitutions=1 @lowercase_substitutions=0 @status=302\n"
        "^/case/(.*)$ http://result.test/folded/$1 @caseless=1 @lowercase_substitutions @dns_timeout=-1 @status=302\n"
        "^/bare/(.*)$ http://result.test/bare/$1 @caseless @lowercase_substitutions=1 @status=302\n",
    )
    ats.remap_config.add_line("map http://flags.test/ http://127.0.0.1/ @plugin=regex_remap.so @pparam=flags.conf")
    curl = Curl(ats_factory.run_directory)
    ats.start()
    for path, expected in (("case/MiXeD", "sensitive/MiXeD"), ("CASE/MiXeD", "folded/mixed"), ("BARE/MiXeD", "bare/mixed")):
        output = _request(f"http://flags.test/{path}", _ats=ats, _curl=curl)
        assert "HTTP/1.1 302" in output and f"Location: http://result.test/{expected}" in output, output


def test_regex_remap_bad_config(ats_factory: ATSFactory) -> None:
    """Invalid regex_remap configurations fail instance initialization."""
    cases = (
        ("missing-config", "", r"missing configuration file"),
        ("invalid-option", "@pparam=rules.conf @pparam=invalid_opt", r"invalid option 'invalid_opt'"),
        ("prefixed-option", "@pparam=rules.conf @pparam=no-query-string-typo", r"invalid option 'no-query-string-typo'"),
        ("missing-file", "@pparam=nonexistent.conf", r"failed to stat.*nonexistent\.conf"),
        ("missing-subst-comment", "@pparam=missing_subst_comment.conf", r"no substitution string found"),
        ("missing-subst-option", "@pparam=missing_subst_option.conf", r"no substitution string found"),
        ("unknown-strategy", "@pparam=unknown_strategy.conf", r"Unable to resolve strategy: 'nonexistent_strategy'"),
        ("bad-regex", "@pparam=bad_regex.conf", r"Regex compile failed"),
        ("bad-rule-option", "@pparam=bad_rule_option.conf", r"bad_rule_option\.conf: line 2"),
        ("missing-at-prefix", "@pparam=missing_at_prefix.conf", r"Option missing '@' prefix: active_timeout=500"),
        ("missing-at-only-option", "@pparam=missing_at_only.conf", r"Option missing '@' prefix: status=302"),
        ("missing-option-val", "@pparam=missing_val.conf", r"can't create a new regex remap rule"),
        ("bad-caseless", "@pparam=bad_case.conf", r"Invalid caseless value"),
        ("empty-lowercase", "@pparam=empty_lower.conf", r"Invalid lowercase_substitutions value"),
        ("negative-timeout", "@pparam=neg_timeout.conf", r"Invalid dns_timeout value '-2'"),
        ("short-status", "@pparam=short_status.conf", r"Invalid status value '99'"),
        ("bad-status-number", "@pparam=bad_status.conf", r"Invalid status value '302oops'"),
        ("out-of-range-status", "@pparam=out_of_range_status.conf", r"Invalid status value '600'"),
        ("bad-timeout-number", "@pparam=bad_timeout.conf", r"Invalid active_timeout value 'abc'"),
        (
            "out-of-range-number",
            "@pparam=out_of_range.conf",
            r"Invalid connect_timeout value '99999999999999999999'",
        ),
        (
            "bad-int-override",
            "@pparam=bad_int.conf",
            r"Invalid integer value '10oops' for 'proxy\.config\.http\.keep_alive_no_activity_timeout_in'",
        ),
        (
            "nan-float-override",
            "@pparam=nan_float.conf",
            r"Invalid float value 'nan' for 'proxy\.config\.http\.background_fill_completed_threshold'",
        ),
        (
            "bad-float-override",
            "@pparam=bad_float.conf",
            r"Invalid float value '0\.5oops' for 'proxy\.config\.http\.background_fill_completed_threshold'",
        ),
    )
    config_files = {
        "invalid-option": ("rules.conf", "^/ http://127.0.0.1/\n"),
        "prefixed-option": ("rules.conf", "^/ http://127.0.0.1/\n"),
        "missing-subst-comment": ("missing_subst_comment.conf", "^/old # ordinary comment\n"),
        "missing-subst-option": ("missing_subst_option.conf", "^/old @status=302\n"),
        "unknown-strategy": ("unknown_strategy.conf", "^/ http://127.0.0.1/ @strategy=nonexistent_strategy\n"),
        "bad-regex": ("bad_regex.conf", "[invalid(regex http://127.0.0.1/\n^/valid http://127.0.0.1/\n"),
        "bad-rule-option": ("bad_rule_option.conf", "# comment\n^/ http://127.0.0.1/ @bogus=1\n"),
        "missing-at-prefix": ("missing_at_prefix.conf", "^/ http://127.0.0.1/ @status=302 active_timeout=500\n"),
        "missing-at-only-option": ("missing_at_only.conf", "^/ http://127.0.0.1/ status=302\n"),
        "missing-option-val": ("missing_val.conf", "^/ http://127.0.0.1/ @status @active_timeout=302\n"),
        "bad-caseless": ("bad_case.conf", "^/ http://127.0.0.1/ @caseless=garbage\n"),
        "empty-lowercase": ("empty_lower.conf", "^/ http://127.0.0.1/ @lowercase_substitutions=\n"),
        "negative-timeout": ("neg_timeout.conf", "^/ http://127.0.0.1/ @dns_timeout=-2\n"),
        "short-status": ("short_status.conf", "^/ http://127.0.0.1/ @status=99\n"),
        "bad-status-number": ("bad_status.conf", "^/ http://127.0.0.1/ @status=302oops\n"),
        "out-of-range-status": ("out_of_range_status.conf", "^/ http://127.0.0.1/ @status=600\n"),
        "bad-timeout-number": ("bad_timeout.conf", "^/ http://127.0.0.1/ @active_timeout=abc\n"),
        "out-of-range-number": ("out_of_range.conf", "^/ http://127.0.0.1/ @connect_timeout=99999999999999999999\n"),
        "bad-int-override": (
            "bad_int.conf",
            "^/ http://127.0.0.1/ @proxy.config.http.keep_alive_no_activity_timeout_in=10oops\n",
        ),
        "nan-float-override": (
            "nan_float.conf",
            "^/ http://127.0.0.1/ @proxy.config.http.background_fill_completed_threshold=nan\n",
        ),
        "bad-float-override": (
            "bad_float.conf",
            "^/ http://127.0.0.1/ @proxy.config.http.background_fill_completed_threshold=0.5oops\n",
        ),
    }
    for name, params, error_marker in cases:
        ats = ats_factory.create(f"ats-bad-{name}", enable_cache=False)
        if not ats.plugin_exists("regex_remap.so"):
            pytest.skip("regex_remap.so is not installed")
        if name in config_files:
            filename, content = config_files[name]
            ats.write_config_file(filename, content)
        ats.remap_config.add_line(f"map http://{name}.example.com/ http://127.0.0.1/ @plugin=regex_remap.so {params}")
        ats.expect_start_failure(error_marker)
        ats.start()
        traffic_out = ats.traffic_out.read_text(errors="replace") if ats.traffic_out.exists() else ""
        assert "Traffic Server is fully initialized" not in traffic_out
