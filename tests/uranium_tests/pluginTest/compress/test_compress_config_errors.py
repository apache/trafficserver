#!/usr/bin/env python3
"""Origin server that sends a large, cacheable, uncompressed JSON body.

The response has no Vary header, so a later request that accepts br or gzip
is served from the stored identity object through a compress.so transform.
"""

#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory, wait_for_file_lines

CONFIG = """\
enabeld true
cache yes
minimum-content-length 1k
flush
"""

# Each mistake in CONFIG, as the plugin reports it.
EXPECTED = (
    r'ERROR: .*failed to interpret "enabeld" at line 1',
    r'ERROR: .*"yes" is not "true" or "false" for cache at line 2',
    r'ERROR: .*"1k" is not a number for minimum-content-length at line 3',
    r"ERROR: .*no value for flush at the end of the file",
)


def test_compress_config_errors(ats_factory: ATSFactory, tmp_path: Path) -> None:
    """The plugin reports each mistake in compress.config in the diagnostic log.

    :param ats_factory: Factory for isolated proxy instances.
    :param tmp_path: Directory for the generated configuration file.
    """
    ats = ats_factory.create("ts")
    if not ats.plugin_exists("compress.so"):
        pytest.skip("compress.so is required")
    config = tmp_path / "compress-errors.config"
    config.write_text(CONFIG, encoding="utf-8")
    ats.copy_to_config(config)
    ats.plugin_config.add_line(f"compress.so {ats.config_directory / config.name}")
    ats.allow_errors(r"configuration\.cc")
    ats.start()

    for expression in EXPECTED:
        wait_for_file_lines(ats.diags_log, expression, 1)
