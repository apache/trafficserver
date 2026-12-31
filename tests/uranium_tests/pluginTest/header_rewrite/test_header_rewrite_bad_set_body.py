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

from collections.abc import Mapping, Sequence

import pytest

from tools.uranium.services import ATS, ATSFactory


def configure_failure(
    name: str,
    rule_lines: Sequence[str],
    error_marker: str,
    records: Mapping[str, int] | None = None,
    files: Mapping[str, str] | None = None,
    *,
    _ats_factory: ATSFactory,
) -> ATS:
    """Configure one invalid header_rewrite startup scenario.

    :param name: Unique scenario and ATS process name.
    :param rule_lines: Invalid header_rewrite rule lines.
    :param error_marker: Regular expression expected in diagnostics.
    :param records: Optional ATS record overrides.
    :param files: Optional inline configuration files.
    :return: ATS process configured to expect startup failure.

    :param _ats_factory: Test-local ats factory configured by the test.
    """

    ats = _ats_factory.create(name, enable_cache=False)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    if records:
        ats.records.update(records)
    if files:
        for filename, content in files.items():
            ats.write_config_file(filename, content)
    rule_name = f"{name}.conf"
    ats.write_config_file(rule_name, "\n".join(rule_lines) + "\n")
    ats.remap_config.add_line(f"map http://{name}.example.com/ http://127.0.0.1/ @plugin=header_rewrite.so @pparam={rule_name}")
    ats.expect_start_failure(error_marker)
    return ats


def verify_failure(ats: ATS) -> None:
    """Start ATS and ensure it never reaches full initialization.

    :param ats: ATS process configured for an expected startup failure.
    """

    ats.start()
    traffic_out = ats.traffic_out.read_text(errors="replace") if ats.traffic_out.exists() else ""
    assert "Traffic Server is fully initialized" not in traffic_out


def test_header_rewrite_bad_set_body(ats_factory: ATSFactory) -> None:
    """Invalid set-body rules fail startup with a useful diagnostic.

    :param ats_factory: Factory for isolated ATS processes.
    """

    hook = "cond %{REMAP_PSEUDO_HOOK}"
    cases = (
        (
            "missing-body-file",
            [hook, "  set-body-from-file no-such-body.json application/json"],
            r"unable to load body file.*no-such-body\.json",
            None,
            None,
        ),
        (
            "oversized-body-file",
            [hook, "  set-body-from-file too-large-body.json application/json"],
            r"exceeds proxy\.config\.body_factory\.response_max_size.*8",
            {"proxy.config.body_factory.response_max_size": 8},
            {"too-large-body.json": '{"error":"too large"}'},
        ),
        ("ambiguous-body-arguments", [hook, "  set-body Sorry, page not found"], r"accepts at most two arguments", None, None),
        (
            "invalid-body-mime",
            [hook, "  set-body Sorry not-a-mime-type"],
            r"Content-Type must be a MIME type containing '/'",
            None,
            None,
        ),
        (
            "duplicate-modifiers",
            [hook, "  cond %{CLIENT-HEADER:foo} =bar [AND,AND]", "  set-header X-Test yes"],
            r"Duplicate modifier",
            None,
            None,
        ),
        ("duplicate-expansion-mod", [hook, "set-header X-Path %{CLIENT-URL:PATH [NORM,NORM]}"], r"Duplicate modifier", None, None),
        (
            "bare-unclosed-expansion",
            [hook, "set-header X-Test %{"],
            r"unterminated condition in value",
            None,
            None,
        ),
        (
            "prefixed-unclosed-expansion",
            [hook, "set-header X-Test prefix%{"],
            r"unterminated condition in value",
            None,
            None,
        ),
        (
            "unterminated-expansion",
            [hook, "set-header X-Test %{CLIENT-URL:PATHX"],
            r"unterminated condition in value",
            None,
            None,
        ),
        ("unknown-expansion", [hook, "set-header X-Test %{NO-SUCH-CONDITION}"], r"unknown condition in value", None, None),
        (
            "conflicting-connectives",
            [hook, "cond %{CLIENT-HEADER:foo} =bar [OR,AND]", "set-header X-Test yes"],
            r"Can't have both AND and OR",
            None,
            None,
        ),
        (
            "modified-else",
            [hook, "cond %{CLIENT-HEADER:foo} =bar", "set-header X-Test yes", "else [AD]", "set-header X-Test no"],
            r"Unknown modifier",
            None,
            None,
        ),
        (
            "else-with-extra-token",
            [hook, "cond %{CLIENT-HEADER:foo} =bar", "set-header X-Test yes", "else typo", "set-header X-Test no"],
            r"else takes no arguments",
            None,
            None,
        ),
        (
            "empty-else-at-eof",
            [hook, "cond %{CLIENT-HEADER:foo} =bar", "set-header X-Test yes", "else"],
            r"ELSE clause without operators",
            None,
            None,
        ),
        (
            "empty-elif-before-else",
            [
                hook,
                "cond %{CLIENT-HEADER:foo} =bar",
                "set-header X-Test yes",
                "elif",
                "cond %{CLIENT-HEADER:bar} =baz",
                "else",
                "set-header X-Test no",
            ],
            r"ELIF conditions without operators",
            None,
            None,
        ),
        (
            "empty-nested-else",
            [
                hook,
                "cond %{CLIENT-HEADER:foo} =bar",
                "if",
                "cond %{CLIENT-HEADER:bar} =baz",
                "set-header X-Inner yes",
                "else",
                "endif",
                "set-header X-Outer yes",
            ],
            r"ELSE clause without operators",
            None,
            None,
        ),
        (
            "hook-with-extra-arg",
            ["cond %{READ_RESPONSE_HDR_HOOK} typo", "  set-header X-Test yes"],
            r"hook condition %\{READ_RESPONSE_HDR_HOOK\} takes no arguments",
            None,
            None,
        ),
        (
            "else-after-else",
            [
                hook,
                "cond %{CLIENT-HEADER:foo} =bar",
                "set-header X-Test yes",
                "else",
                "set-header X-Test a",
                "else",
                "set-header X-Test b",
            ],
            r"ELSE clause not allowed after ELSE",
            None,
            None,
        ),
        (
            "elif-after-else",
            [
                hook,
                "cond %{CLIENT-HEADER:foo} =bar",
                "set-header X-Test yes",
                "else",
                "set-header X-Test a",
                "elif",
                "cond %{CLIENT-HEADER:bar} =baz",
                "set-header X-Test b",
            ],
            r"ELIF clause not allowed after ELSE",
            None,
            None,
        ),
        (
            "unclosed-group-before-else",
            [hook, "cond %{GROUP}", "else", "cond %{GROUP:END}", "set-header X-Test yes"],
            r"mismatched %\{GROUP\} conditions",
            None,
            None,
        ),
        (
            "unclosed-group-at-eof",
            [hook, "cond %{GROUP}", "cond %{CLIENT-HEADER:foo} =bar", "set-header X-Test yes"],
            r"missing final %\{GROUP:END\} condition",
            None,
            None,
        ),
        (
            "empty-brackets",
            [hook, "  cond %{CLIENT-HEADER:foo} =bar []", "  set-header X-Test yes"],
            r"Empty modifier in list",
            None,
            None,
        ),
        (
            "whitespace-brackets",
            [hook, '  cond %{CLIENT-HEADER:foo} =bar "[   ]"', "  set-header X-Test yes"],
            r"Empty modifier in list",
            None,
            None,
        ),
        (
            "unknown-operator-modifier",
            [hook, "  set-header X-Test yes [BOGUS]"],
            r"Unknown modifier\(s\): \[BOGUS\]",
            None,
            None,
        ),
        (
            "trailing-comma-modifier",
            ["cond %{READ_RESPONSE_HDR_HOOK} [AND,]", "  set-header X-Test yes"],
            r"Empty modifier in list",
            None,
            None,
        ),
        (
            "leading-comma-modifier",
            ["cond %{READ_RESPONSE_HDR_HOOK} [,AND]", "  set-header X-Test yes"],
            r"Empty modifier in list",
            None,
            None,
        ),
        (
            "duplicate-hook-modifiers",
            ["cond %{READ_RESPONSE_HDR_HOOK} [AND,AND]", "  set-header X-Test yes"],
            r"Duplicate modifier",
            None,
            None,
        ),
        (
            "unknown-hook-modifier",
            ["cond %{READ_RESPONSE_HDR_HOOK} [AD]", "  set-header X-Test yes"],
            r"Unknown modifier\(s\): \[AD\]",
            None,
            None,
        ),
        (
            "unclosed-modifiers",
            [hook, "  cond %{CLIENT-HEADER:foo} =bar [AND", "  set-header X-Test yes"],
            r"mods have to be enclosed in \[\]",
            None,
            None,
        ),
        (
            "condition-without-operator",
            [hook, "  cond %{CLIENT-HEADER:foo} =bar"],
            r"conditions without operators are not allowed",
            None,
            None,
        ),
        (
            "orphan-short-modifier",
            [hook, "  set-header X-Test yes", "[L]"],
            r"modifiers must follow a condition or operator: \[L\]",
            None,
            None,
        ),
        (
            "orphan-long-modifier",
            [hook, "  set-header X-Test yes", "[AND,NOCASE,NOT,L,QSA,I,EXT,PRE]"],
            r"modifiers must follow a condition or operator: \[AND,NOCASE,NOT,L,QSA,I,EXT,PRE\]",
            None,
            None,
        ),
        (
            "cond-with-only-modifier",
            [hook, "  set-header X-Test yes", "cond [L]"],
            r"cond must be followed by a condition",
            None,
            None,
        ),
        (
            "cond-without-condition",
            [hook, "  set-header X-Test yes", "cond"],
            r"cond must be followed by a condition",
            None,
            None,
        ),
        (
            "unclosed-group-on-parse-error",
            [hook, "  cond %{GROUP}", "  cond %{CLIENT-HEADER:foo} =bar", "  cond %{CLIENT-HEADER:bar} =baz [AND"],
            r"mods have to be enclosed in \[\]",
            None,
            None,
        ),
    )
    for name, rules, marker, records, files in cases:
        verify_failure(configure_failure(name, rules, marker, records, files, _ats_factory=ats_factory))


def test_header_rewrite_global_bad_config(ats_factory: ATSFactory) -> None:
    """Loading an invalid configuration as a global plugin triggers TSFatal."""
    ats = ats_factory.create("ats-global-bad-config", enable_cache=False)
    if not ats.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    ats.write_config_file("bad_global.conf", "cond %{CLIENT-HEADER:foo} =bar [AND,AND]\nset-header X-Test yes\n")
    ats.plugin_config.add_line("header_rewrite.so bad_global.conf")
    ats.expect_start_failure(r"failed to parse configuration file bad_global\.conf", return_code=(33, 70))
    verify_failure(ats)


def test_header_rewrite_bad_plugin_options(ats_factory: ATSFactory) -> None:
    """Invalid plugin options or missing remap config files fail startup."""
    ats_remap_opt = ats_factory.create("ats-bad-remap-opt", enable_cache=False)
    if not ats_remap_opt.plugin_exists("header_rewrite.so"):
        pytest.skip("header_rewrite.so is required")
    ats_remap_opt.write_config_file("valid.conf", "set-header X-Test yes\n")
    ats_remap_opt.remap_config.add_line(
        "map http://bad-opt.example.com/ http://127.0.0.1/ @plugin=header_rewrite.so @pparam=--timezone=BAD @pparam=valid.conf"
    )
    ats_remap_opt.expect_start_failure(r"Unknown value for timezone parameter: BAD")
    verify_failure(ats_remap_opt)

    ats_remap_no_file = ats_factory.create("ats-missing-remap-file", enable_cache=False)
    ats_remap_no_file.remap_config.add_line(
        "map http://no-file.example.com/ http://127.0.0.1/ @plugin=header_rewrite.so @pparam=--timezone=GMT"
    )
    ats_remap_no_file.expect_start_failure(r"Unable to create remap instance, need config file")
    verify_failure(ats_remap_no_file)

    ats_global_opt = ats_factory.create("ats-bad-global-opt", enable_cache=False)
    ats_global_opt.write_config_file("valid_global.conf", "set-header X-Test yes\n")
    ats_global_opt.plugin_config.add_line("header_rewrite.so --timezone=BAD valid_global.conf")
    ats_global_opt.expect_start_failure(r"Unknown value for timezone parameter: BAD", return_code=(33, 70))
    verify_failure(ats_global_opt)
