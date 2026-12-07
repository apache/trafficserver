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

from collections.abc import Callable
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory, wait_for_file_lines

LEAF_KEY_FILENAME = "certifier-leaf.key"
DISABLED_ERROR = r"\[certifier\] unable to initialize plugin \(disabled\): no leaf key"


def write_malformed_key(path: Path) -> None:
    """Store text that is not a PEM private key.

    :param path: Leaf key file to create.
    """

    path.write_text("not a private key\n")


def write_looping_symlink(path: Path) -> None:
    """Make the key path a symlink to itself, which cannot be opened even by root.

    :param path: Leaf key file to create.
    """

    path.symlink_to(path.name)


CASES = [
    ("malformed", write_malformed_key, r"\[certifier\] failed to parse leaf key"),
    ("unopenable", write_looping_symlink, r"\[certifier\] failed to open leaf key"),
]


@pytest.mark.parametrize("name,make_key,expected_error", CASES, ids=[case[0] for case in CASES])
def test_certifier_unusable_leaf_key(
    ats_factory: ATSFactory, name: str, make_key: Callable[[Path], None], expected_error: str
) -> None:
    """Disable the plugin, and keep the existing file, when the stored leaf key cannot be used.

    Replacing the key would invalidate every certificate in the store, so the
    plugin reports the problem instead.

    :param ats_factory: Factory owning the proxy.
    :param name: Description of how the key file is unusable.
    :param make_key: Creates the unusable key file at the given path.
    :param expected_error: Required diagnostic regular expression.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("certifier.so"):
        pytest.skip("certifier.so is required")
    store = ats.config_directory / "certifier-store"
    store.mkdir(parents=True, exist_ok=True)
    key_path = store / LEAF_KEY_FILENAME
    make_key(key_path)
    ats.plugin_config.add_line(f"certifier.so --store={store} --max=10")
    for expression in (expected_error, DISABLED_ERROR):
        ats.allow_errors(expression)
    ats.start()
    wait_for_file_lines(ats.diags_log, expected_error, 1)
    wait_for_file_lines(ats.diags_log, DISABLED_ERROR, 1)
    assert key_path.is_symlink() or key_path.read_text() == "not a private key\n", f"{name} key file was replaced"
