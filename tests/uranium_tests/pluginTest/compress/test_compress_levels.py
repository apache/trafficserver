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
import sys

import pytest

from tools.uranium.services import ATSFactory, Curl, ServiceFactory

# Each case is the algorithm, the setting, the value that gives the larger output and the value
# that gives the smaller output.
CASES = (
    ("gzip", "gzip-compression-level", 1, 9),
    ("br", "brotli-compression-level", 0, 9),
    ("br", "brotli-lgwin", 10, 24),
)


@pytest.mark.parametrize(("algorithm", "setting", "weak", "strong"), CASES)
def test_compress_levels(
    ats_factory: ATSFactory,
    services: ServiceFactory,
    curl: Curl,
    tmp_path: Path,
    algorithm: str,
    setting: str,
    weak: int,
    strong: int,
) -> None:
    """A compression setting in compress.config changes the size of the output.

    :param ats_factory: Factory for isolated proxy instances.
    :param services: Factory owning the origin.
    :param curl: Transport-aware client.
    :param tmp_path: Directory for the generated configuration files.
    :param algorithm: The content coding that the client accepts.
    :param setting: The compress.config setting.
    :param weak: The value of the setting that gives the larger output.
    :param strong: The value of the setting that gives the smaller output.
    """
    directory = Path(__file__).parent
    port = services.allocate_port()
    origin = services.process(
        "origin",
        (sys.executable, directory / "compress_text_origin.py", "--port", str(port)),
        ready_port=port,
    )
    ats = ats_factory.create("ts")
    if not ats.plugin_exists("compress.so"):
        pytest.skip("compress.so is required")
    if algorithm == "br" and not ats.has_feature("TS_HAS_BROTLI"):
        pytest.skip("compress.so with brotli support is required")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "compress",
            # The default value removes an Accept-Encoding that does not have gzip.
            "proxy.config.http.normalize_ae": 0,
        }
    )
    for value in (weak, strong):
        config = tmp_path / f"compress-{value}.config"
        config.write_text(
            f"cache false\ncompressible-content-type text/*\nsupported-algorithms {algorithm}\n{setting} {value}\n",
            encoding="utf-8",
        )
        ats.copy_to_config(config)
        ats.remap_config.add_line(
            f"map /{value}/ http://127.0.0.1:{port}/ @plugin=compress.so @pparam={ats.config_directory / config.name}"
        )
    origin.start()
    ats.start()

    def compressed_size(value: int) -> int:
        """Return the number of body bytes that ATS sends for the configuration with @a value."""
        result = curl.run_for(
            ats,
            f"--http1.1 --silent --output /dev/null --max-time 20 --header 'Accept-Encoding: {algorithm}' "
            f"--write-out '%{{http_code}} %header{{content-encoding}} %{{size_download}}' "
            f"http://127.0.0.1:{ats.http_port}/{value}/text",
        )
        assert result.returncode == 0, result.output
        status, encoding, size = result.stdout.split()
        assert (status, encoding) == ("200", algorithm)
        return int(size)

    assert compressed_size(strong) < compressed_size(weak)
