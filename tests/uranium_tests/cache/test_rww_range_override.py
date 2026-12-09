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
"""Verify a remap rule's read-while-writer mode decides how a Range request reads an unfinished cache write."""

from dataclasses import dataclass
from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
WRITER_HOST = "rww-writer.example.com"
READER_HOST = "rww-reader.example.com"
BODY_SIZE = 4 * 1024 * 1024
# More than one cache fragment, so the reader can attach before the write completes.
FIRST_PART_SIZE = 2 * 1024 * 1024
ORIGIN_PAUSE_SECONDS = 4
# The end of the body, which the origin sends only after its pause.
RANGE_PAST_WRITTEN_FRAGMENTS = f"{BODY_SIZE - 100}-{BODY_SIZE - 1}"
REQUEST_RECEIVED = "Received request"
FORCED_TO_ORIGIN_MESSAGE = "range can't be satisfied from cache, force origin request"

RANGE_FORCED_TO_ORIGIN = True  # The range check turns the cache hit into an origin request.
RANGE_READ_FROM_WRITE = False  # The range check leaves the reader on the cache write.


@dataclass(frozen=True)
class RangeModeCase:
    description: str  # What the case exercises.
    mode: int  # The reader rule's proxy.config.cache.enable_read_while_writer.
    origin_requests: int  # Requests the origin receives for the writer and the reader together.
    reader_status: int  # Status the reader receives.
    reader_body_bytes: int  # Body bytes the reader receives.
    is_range_forced_to_origin: bool  # Whether the reader's mode makes the range check send it to the origin.


RANGE_MODE_CASES = [
    RangeModeCase("mode 1 waits for the writer to reach the range", 1, 1, 206, 100, RANGE_READ_FROM_WRITE),
    # The origin ignores Range, so its full response passes through.
    RangeModeCase("mode 2 sends a range the writer has not reached to the origin", 2, 2, 200, BODY_SIZE, RANGE_FORCED_TO_ORIGIN),
]


def configure_origin(services: ServiceFactory, port: int) -> ProcessService:
    """Create the origin that pauses partway through the body.

    :param services: Factory for bespoke support processes.
    :param port: TCP port on which the origin listens.
    """

    return services.process(
        "origin",
        (
            sys.executable,
            TEST_DIRECTORY / "rww_paced_origin.py",
            str(port),
            "--body-size",
            str(BODY_SIZE),
            "--first-part-size",
            str(FIRST_PART_SIZE),
            "--pause",
            str(ORIGIN_PAUSE_SECONDS),
        ),
        ready_port=port,
    )


def configure_ats(ats_factory: ATSFactory, origin_port: int, mode: int) -> ATS:
    """Map both hosts to one cache key, with read-while-writer only on the reader's rule.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin_port: Port of the paced origin.
    :param mode: Read-while-writer mode the reader's rule sets.
    """

    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|http_range|cache_read_agg",
            "proxy.config.cache.enable_read_while_writer": 0,
            "proxy.config.cache.read_while_writer.max_retries": 30,
        }
    )
    ats.remap_config.add_line(f"map http://{WRITER_HOST}/ http://127.0.0.1:{origin_port}/")
    ats.remap_config.add_line(
        f"map http://{READER_HOST}/ http://127.0.0.1:{origin_port}/ @plugin=conf_remap.so"
        f" @pparam=proxy.config.cache.enable_read_while_writer={mode}"
    )
    return ats


def configure_client(services: ServiceFactory, name: str, ats: ATS, host: str, *extra_args: str) -> ProcessService:
    """Create a client that requests the shared object through the remap rule for ``host``.

    :param services: Factory for bespoke support processes.
    :param name: Name of the client process.
    :param ats: Traffic Server instance to send the request to.
    :param host: Host header selecting the remap rule.
    :param extra_args: Additional arguments for the client script.
    """

    return services.process(
        name,
        (sys.executable, TEST_DIRECTORY / "rww_client.py", str(ats.http_port), host, "/object", *extra_args),
    )


@pytest.mark.parametrize("case", RANGE_MODE_CASES, ids=lambda case: case.description)
def test_rww_range_follows_remap_mode(ats_factory: ATSFactory, services: ServiceFactory, case: RangeModeCase) -> None:
    """A Range reader of an unfinished write uses its rule's read-while-writer mode, not the global one.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin and client processes.
    :param case: The reader rule's mode and the origin traffic it implies.
    """
    origin_port = services.allocate_port()
    origin = configure_origin(services, origin_port)
    ats = configure_ats(ats_factory, origin_port, case.mode)
    writer = configure_client(services, "writer", ats, WRITER_HOST)
    reader = configure_client(services, "reader", ats, READER_HOST, "--range", RANGE_PAST_WRITTEN_FRAGMENTS)

    origin.start()
    ats.start()
    writer.start()
    origin.wait_for_output(REQUEST_RECEIVED)
    reader.start()

    reader_result = reader.wait(timeout=20)
    assert reader_result.returncode == 0, reader_result.output
    assert f"HTTP/1.1 {case.reader_status} " in reader_result.output, reader_result.output
    assert f"BODY_BYTES={case.reader_body_bytes}" in reader_result.output, reader_result.output
    writer_result = writer.wait(timeout=20)
    assert writer_result.returncode == 0, writer_result.output
    assert f"BODY_BYTES={BODY_SIZE}" in writer_result.output, writer_result.output
    assert origin.output.count(REQUEST_RECEIVED) == case.origin_requests, origin.output
    # A reader that never attached would also reach the origin, so check that the range check sent it there.
    debug_output = ats.traffic_out.read_text(errors="replace")
    assert (FORCED_TO_ORIGIN_MESSAGE in debug_output) == case.is_range_forced_to_origin
