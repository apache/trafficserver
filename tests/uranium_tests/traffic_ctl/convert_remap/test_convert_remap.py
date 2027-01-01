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


def convert(source: str, gold: str, *, output: str = "-", ats: ATS, test_dir: Path) -> None:
    """Convert one legacy remap.config and compare the result with its gold file.

    :param source: Legacy remap.config file name under legacy_config.
    :param gold: Expected remap.yaml file name under gold.
    :param output: Output path for traffic_ctl, or "-" for stdout.
    :param ats: Traffic Server instance whose environment runs traffic_ctl.
    :param test_dir: Directory holding this test's input and gold files.
    """

    result = ats.traffic_ctl("config", "convert", "remap", str(test_dir / "legacy_config" / source), output)
    assert result.returncode == 0, result.output
    actual = result.stdout if output == "-" else (ats.run_directory / output).read_text()
    assert_matches_gold(actual, test_dir / "gold" / gold)


def test_convert_remap(ats_factory: ATSFactory) -> None:
    """traffic_ctl converts remap.config directives, filters and rule options to remap.yaml.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    test_dir = Path(__file__).parent
    ats = configure_ats(ats_factory)

    ats.start()
    convert("basic.config", "basic.yaml", ats=ats, test_dir=test_dir)
    convert("basic.config", "basic.yaml", output="generated.yaml", ats=ats, test_dir=test_dir)
