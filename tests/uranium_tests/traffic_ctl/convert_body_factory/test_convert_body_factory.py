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


def convert(source: str, gold: str, *, output: str = "-", _ats: ATS, _source: Path) -> None:
    """Convert one .body_factory_info input and compare against its gold YAML file.

    :param _ats: Test-local ats configured by the test.
    :param _source: Test-local source directory.
    :param source: Input legacy file name.
    :param gold: Expected gold file name.
    :param output: Output path or ``-`` for stdout.
    """
    result = _ats.traffic_ctl(
        "config",
        "convert",
        "body_factory",
        str(_source / "legacy_config" / source),
        output,
    )
    assert result.returncode == 0, result.output
    actual = result.stdout if output == "-" else (_ats.run_directory / output).read_text()
    assert_matches_gold(actual, _source / "gold" / gold)


def test_convert_body_factory(ats_factory: ATSFactory) -> None:
    """traffic_ctl converts .body_factory_info to body_factory.yaml.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    _source = Path(__file__).parent
    _ats = ats_factory.create("ts", enable_cache=False)

    _ats.start()
    convert("basic.info", "basic.yaml", _ats=_ats, _source=_source)
    convert("commented.info", "commented.yaml", _ats=_ats, _source=_source)
    convert("basic.info", "basic.yaml", output="body_factory.yaml", _ats=_ats, _source=_source)

    missing = _ats.traffic_ctl("config", "convert", "body_factory", str(_source / "legacy_config" / "missing.info"), "-")
    assert missing.returncode != 0
