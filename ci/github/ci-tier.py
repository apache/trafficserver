#!/usr/bin/env python3
#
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
"""Prints the CI tier a pull request needs, given the paths it changes.

A pull request's tier is the most demanding tier any of its changed files
needs, so that a change touching only documentation or only end-to-end test
content does not occupy the shared runners with builds it cannot affect.
Tiers, from least to most work:

    none   - no checks run.
    quick  - only the Format, RAT, Docs and Doxygen checks run.
    urtest - the quick checks plus the Uranium tests run.
    full   - everything runs.

Changed paths are read one per line from standard input. A path that matches
none of the patterns needs the full tier, as does an empty list, since that
means the changes could not be determined. With --outputs, the tier is
printed as GitHub Actions step outputs: tier=<tier>, plus <name>=true for
each tier above none that the pull request's tier includes.
"""

import argparse
import re
import sys

TIERS = ["none", "quick", "urtest", "full"]

# Each pattern must match the whole path.
TIER_PATTERNS = {
    "none": [
        r"\.asf\.yaml",
    ],
    "quick": [
        r"doc/.*",
        # The workflows define the checks themselves, so they need them all.
        r"\.github/(?!workflows/).*",
        r"[^/]+\.md",
        r"\.claude/.*",
        r"\.cursor/.*",
        r"\.vscode/.*",
        r"\.vimrc",
        r"emacs-style(/.*)?",
        r"\.git-blame-ignore-revs",
        r"\.gitignore",
        r"STATUS",
    ],
    "urtest": [
        # End-to-end test content, excluding the test plugins that CMake
        # compiles.
        r"tests/uranium_tests/(?!.*(\.(c|cc|cpp|h|hpp)|CMakeLists\.txt)$).*",
    ],
}


def tier_for_path(path: str) -> str:
    """Return the least demanding tier that covers a change to a path.

    :param path: A repository-relative path the pull request changes.
    """
    for tier in TIERS[:-1]:
        if any(re.fullmatch(pattern, path) for pattern in TIER_PATTERNS[tier]):
            return tier
    return "full"


def tier_for_paths(paths: list[str]) -> str:
    """Return the tier a pull request that changes these paths needs.

    :param paths: Every repository-relative path the pull request changes,
        including the old path of each renamed file.
    """
    if not paths:
        return "full"
    return max((tier_for_path(path) for path in paths), key=TIERS.index)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--outputs", action="store_true", help="print the tier as GitHub Actions step outputs")
    args = parser.parse_args()

    paths = [line.strip() for line in sys.stdin if line.strip()]
    tier = tier_for_paths(paths)
    if not args.outputs:
        print(tier)
        return
    print(f"tier={tier}")
    for included in TIERS[1 : TIERS.index(tier) + 1]:
        print(f"{included}=true")


if __name__ == "__main__":
    main()
