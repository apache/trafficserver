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
"""Verify conf_remap can turn read-while-writer on for one remap rule while it is off globally."""

from dataclasses import dataclass
from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
HOST = "rww.example.com"
REQUEST_RECEIVED = "Received request"
FIRST_RESPONSE = "X-Response: first-origin"
SECOND_RESPONSE = "X-Response: second-origin"
OK_STATUS = "HTTP/1.1 200 "
# Long enough that a second request refused the write still finds it open after its open read retries.
FIRST_DELAY = 2

ENABLE_RWW = "proxy.config.cache.enable_read_while_writer=1"
# A positive background fill threshold keeps read-while-writer off, so a rule that wants it must clear the global 0.5.
CLEAR_BACKGROUND_FILL = "proxy.config.http.background_fill_completed_threshold=0"
# Keep a failed wait on the read-while-writer budget alone: no fresh open read retries, no write failure action.
ONLY_RWW_RETRIES = ("proxy.config.http.cache.max_open_read_retries=0", "proxy.config.http.cache.open_write_fail_action=0")

WAITS_FOR_FILL = True  # The second request reads the first request's cache write.
GOES_TO_ORIGIN = False  # The second request cannot wait and fetches its own copy.


@dataclass(frozen=True)
class OverrideCase:
    description: str  # What the case exercises.
    overrides: tuple[str, ...]  # conf_remap parameters on the rule.
    is_waiting_for_fill: bool  # Whether the second request is served the first request's response.


OVERRIDE_CASES = [
    OverrideCase("override on waits for the fill", (ENABLE_RWW, CLEAR_BACKGROUND_FILL), WAITS_FOR_FILL),
    OverrideCase("global setting goes to the origin", (CLEAR_BACKGROUND_FILL,), GOES_TO_ORIGIN),
    OverrideCase(
        "no retries goes to the origin",
        (ENABLE_RWW, CLEAR_BACKGROUND_FILL, "proxy.config.cache.read_while_writer.max_retries=0"),
        GOES_TO_ORIGIN,
    ),
    OverrideCase("inherited background fill keeps it off", (ENABLE_RWW,), GOES_TO_ORIGIN),
    # Three retries at the default 50 ms delay give up long before the 2 s first response.
    OverrideCase(
        "default retry delay runs out",
        (ENABLE_RWW, CLEAR_BACKGROUND_FILL, "proxy.config.cache.read_while_writer.max_retries=3", *ONLY_RWW_RETRIES),
        GOES_TO_ORIGIN,
    ),
    # The same three retries at 1 s outlast the 2 s first response.
    OverrideCase(
        "overridden retry delay outlasts the fill",
        (
            ENABLE_RWW,
            CLEAR_BACKGROUND_FILL,
            "proxy.config.cache.read_while_writer.max_retries=3",
            *ONLY_RWW_RETRIES,
            "proxy.config.cache.read_while_writer_retry.delay=1000",
        ),
        WAITS_FOR_FILL,
    ),
]


def configure_origin(services: ServiceFactory, port: int, first_delay: float) -> ProcessService:
    """Create the origin that holds the first response and answers later requests at once.

    :param services: Factory for bespoke support processes.
    :param port: TCP port on which the origin listens.
    :param first_delay: Seconds the origin holds the first response.
    """

    return services.process(
        "origin",
        (sys.executable, TEST_DIRECTORY / "rww_ordered_origin.py", str(port), "--first-delay", str(first_delay)),
        ready_port=port,
    )


def configure_ats(ats_factory: ATSFactory, origin_port: int, overrides: tuple[str, ...]) -> ATS:
    """Disable read-while-writer globally and map one rule with the case's conf_remap overrides.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin_port: Port of the ordered origin.
    :param overrides: conf_remap parameters for the rule.
    """

    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|cache|http_cache",
            "proxy.config.cache.enable_read_while_writer": 0,
            "proxy.config.http.background_fill_completed_threshold": 0.5,
            "proxy.config.cache.read_while_writer.max_retries": 30,
            "proxy.config.http.cache.open_write_fail_action": 5,
            "proxy.config.http.cache.max_open_write_retries": 1,
            "proxy.config.http.cache.max_open_write_retry_timeout": 0,
            "proxy.config.http.cache.max_open_read_retries": 3,
            "proxy.config.http.cache.open_read_retry_time": 100,
        }
    )
    pparams = "".join(f" @pparam={override}" for override in overrides)
    ats.remap_config.add_line(f"map http://{HOST}/ http://127.0.0.1:{origin_port}/ @plugin=conf_remap.so{pparams}")
    return ats


def configure_client(services: ServiceFactory, name: str, ats: ATS) -> ProcessService:
    """Create a client that requests the shared object through the rule.

    :param services: Factory for bespoke support processes.
    :param name: Name of the client process.
    :param ats: Traffic Server instance to send the request to.
    """

    return services.process(name, (sys.executable, TEST_DIRECTORY / "rww_client.py", str(ats.http_port), HOST, "/object"))


@pytest.mark.parametrize("case", OVERRIDE_CASES, ids=lambda case: case.description)
def test_rww_follows_conf_remap(ats_factory: ATSFactory, services: ServiceFactory, case: OverrideCase) -> None:
    """A second request for an object being written waits for the write only when its rule allows it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin and client processes.
    :param case: The rule's overrides and what they imply for the second request.
    """
    origin_port = services.allocate_port()
    origin = configure_origin(services, origin_port, FIRST_DELAY)
    ats = configure_ats(ats_factory, origin_port, case.overrides)
    first = configure_client(services, "first", ats)
    second = configure_client(services, "second", ats)

    origin.start()
    ats.start()
    first.start()
    # Start the second request only once the first holds the cache write, so it cannot become the writer itself.
    origin.wait_for_output(REQUEST_RECEIVED)
    second.start()

    second_result = second.wait(timeout=20)
    assert second_result.returncode == 0, second_result.output
    expected = FIRST_RESPONSE if case.is_waiting_for_fill else SECOND_RESPONSE
    assert OK_STATUS in second_result.output, second_result.output
    assert expected in second_result.output, second_result.output
    first_result = first.wait(timeout=20)
    assert first_result.returncode == 0, first_result.output
    assert OK_STATUS in first_result.output, first_result.output
    assert FIRST_RESPONSE in first_result.output, first_result.output
    expected_origin_requests = 1 if case.is_waiting_for_fill else 2
    assert origin.output.count(REQUEST_RECEIVED) == expected_origin_requests, origin.output
