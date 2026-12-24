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
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATSFactory, Curl, ServiceFactory, wait_for_file_lines

ORIGIN_DELAY = 6
CLIENT_MAX_TIME = 20
RELOAD_MESSAGE = "management update event received"


def test_compress_config_reload(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A transaction keeps its compress.so configuration through two reloads.

    The plugin selects the host configuration when it reads the request, and
    uses it again when the origin response arrives. Two reloads occur between
    these points.

    :param ats_factory: Factory for isolated proxy instances.
    :param services: Factory owning the origin.
    :param curl: Transport-aware client.
    """
    directory = Path(__file__).parent
    port = services.allocate_port()
    origin = services.process(
        "origin",
        (sys.executable, directory / "compress_slow_origin.py", "--port", str(port), "--delay", str(ORIGIN_DELAY)),
        ready_port=port,
    )
    ats = ats_factory.create("ts")
    if not ats.plugin_exists("compress.so"):
        pytest.skip("compress.so is required")
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "compress",
        }
    )
    config = directory / "etc" / "compress-cache-false.config"
    ats.copy_to_config(config)
    ats.plugin_config.add_line(f"compress.so {ats.config_directory / config.name}")
    ats.remap_config.add_line(f"map / http://127.0.0.1:{port}/")
    # Make the allocator overwrite freed memory, so that the use of a freed configuration fails.
    ats.set_environment("MallocScribble", "1")
    ats.set_environment("MALLOC_PERTURB_", "85")
    origin.start()
    ats.start()

    def fetch() -> str:
        """Return the status code and Content-Encoding of the transfer, or the curl exit code."""
        result = curl.run_for(
            ats,
            f"--http1.1 --silent --output /dev/null --max-time {CLIENT_MAX_TIME} --header 'Accept-Encoding: gzip' "
            f"--write-out '%{{http_code}} %header{{content-encoding}}' http://127.0.0.1:{ats.http_port}/slow.json",
            timeout=CLIENT_MAX_TIME + 5,
        )
        if result.returncode != 0:
            return f"curl exit {result.returncode}"
        return result.stdout.strip()

    with ThreadPoolExecutor(max_workers=1) as pool:
        transfer = pool.submit(fetch)
        wait_for_file_lines(ats.traffic_out, "Kicking off compress plugin for request", 1)
        for count in (1, 2):
            ats.traffic_ctl("config", "reload")
            wait_for_file_lines(ats.traffic_out, RELOAD_MESSAGE, count)
        assert transfer.result() == "200 gzip"

    assert ats.is_running
