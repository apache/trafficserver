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
"""A failed origin connection that a transaction opened itself releases its read buffer."""

import re
import sys
import time
from pathlib import Path

from tools.uranium.services import ATS, ATSFactory, Curl, ServiceFactory

# A row of the memory dump table for MIOBuffers; the fourth column is the number in use.
IO_ALLOCATOR_ROW = re.compile(r"^(?:[^|\n]*\|){3}\s*(\d+)\s*\|[^\n]*memory/ioAllocator$", re.MULTILINE)
FAILED_REQUESTS = 20


def buffers_in_use(ats: ATS, offset: int, timeout: float = 15) -> int:
    """Wait for a memory dump written after *offset* and return its MIOBuffer in-use count.

    :param ats: Traffic Server instance that dumps its memory use every second.
    :param offset: Size of traffic.out before the requests whose effect is measured.
    :param timeout: Maximum number of seconds to wait for a dump.
    """

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with ats.traffic_out.open("rb") as log:
            log.seek(offset)
            # Skip a row that may have been only partly written at the offset.
            text = log.read().decode(errors="replace").partition("\n")[2]
        counts = IO_ALLOCATOR_ROW.findall(text)
        if counts:
            return int(counts[-1])
        time.sleep(0.25)
    raise AssertionError(f"no memory dump in {ats.traffic_out} after {timeout} s")


def test_origin_connect_failure_buffer(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Each failed origin connection a transaction opened itself returns its read buffer.

    The transaction allocates a read buffer when its connection to the origin opens and hands it
    to the server session once the handshake completes. Here every TLS handshake fails, so no
    session takes the buffer, and the transaction has to free it. An Authorization header keeps
    the session private, so the transaction opens the connection itself. With the per-thread
    freelists disabled, the in-use count in the memory dump is the number of live MIOBuffers.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    port = services.allocate_port()
    # The origin writes its count file in its own working directory.
    origin = services.process(
        "origin",
        [sys.executable, Path(__file__).with_name("resetting_origin.py"), str(port), "accepted"],
        ready_port=port,
    )
    accepted_file = origin.run_directory / "accepted"
    ats = ats_factory.create("ts", server_args=["--disable_pfreelist"])
    ats.remap_config.add_line(f"map / https://127.0.0.1:{port}/")
    ats.records.update(
        {
            "proxy.config.dump_mem_info_frequency": 1,
            "proxy.config.http.connect_attempts_max_retries": 0,
            # Keep connecting to the origin however often it fails.
            "proxy.config.http.connect.down.policy": 0,
            "proxy.config.ssl.client.verify.server.policy": "DISABLED",
        }
    )
    origin.start()
    ats.start()

    def request() -> None:
        result = curl.get(ats, "/", headers={"Host": "www.example.com", "Authorization": "Basic dGVzdDp0ZXN0"}, options="-s")
        assert result.returncode == 0, result.output
        assert "Could Not Connect" in result.output, result.output

    # Measure from after one request, so one-time setup on the request path is not counted.
    request()
    before = buffers_in_use(ats, ats.traffic_out.stat().st_size)
    accepted_before = int(accepted_file.read_text())
    for _ in range(FAILED_REQUESTS):
        request()
    after = buffers_in_use(ats, ats.traffic_out.stat().st_size)
    accepted = int(accepted_file.read_text()) - accepted_before
    ats.stop()

    assert accepted == FAILED_REQUESTS, f"{accepted} of {FAILED_REQUESTS} requests reached the origin"
    assert after - before < FAILED_REQUESTS // 2, (
        f"{after - before} more MIOBuffers in use after {FAILED_REQUESTS} failed origin connections"
    )
