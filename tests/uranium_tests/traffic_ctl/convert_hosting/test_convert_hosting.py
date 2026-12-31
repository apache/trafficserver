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

from tools.uranium.services import ATS, ATSFactory, assert_matches_gold


def configure_ats(ats_factory: ATSFactory) -> ATS:
    """Create the ATS environment used to invoke traffic_ctl.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    return ats_factory.create("ts", enable_cache=False)


def convert(source: str, gold: str, *, output: str = "-", _ats: ATS, _source: Path) -> None:
    """Convert one legacy hosting.config and compare the result with its gold file.

    :param source: Legacy hosting.config under legacy_config.
    :param gold: Expected hosting.yaml under gold.
    :param output: Output file, relative to the run directory, or "-" for stdout.
    :param _ats: Test-local ats configured by the test.
    :param _source: Directory holding this test's inputs.
    """

    result = _ats.traffic_ctl("config", "convert", "hosting", str(_source / "legacy_config" / source), output)
    assert result.returncode == 0, result.output
    actual = result.stdout if output == "-" else (_ats.run_directory / output).read_text()
    assert_matches_gold(actual, _source / "gold" / gold)


def test_convert_hosting(ats_factory: ATSFactory) -> None:
    """traffic_ctl converts hosting.config to hosting.yaml and rejects lines it cannot convert.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    _source = Path(__file__).parent
    _ats = configure_ats(ats_factory)

    _ats.start()
    convert("basic.config", "basic.yaml", _ats=_ats, _source=_source)
    convert("empty.config", "empty.yaml", _ats=_ats, _source=_source)
    convert("basic.config", "basic.yaml", output="hosting.yaml", _ats=_ats, _source=_source)

    # Every bad line is reported, by number, rather than silently dropped.
    result = _ats.traffic_ctl("config", "convert", "hosting", str(_source / "legacy_config" / "invalid.config"), "-")
    assert result.returncode != 0, result.output
    assert "duplicate hostname 'www.myhost.com' at line 2" in result.output, result.output
    assert "'one' is not a volume id at line 3" in result.output, result.output
