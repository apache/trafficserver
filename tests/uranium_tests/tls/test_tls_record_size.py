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

from dataclasses import dataclass
from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATS, ATSFactory, OriginServer, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent

MAX_RECORD = "proxy.config.ssl.max_record_size"
RECORD_DEFAULT = 0  # Records are sized by the TLS library.
DYNAMIC = -1  # Small records for the first ~1 MB, then full ones.
# The largest plaintext a TLS record may carry, 2^14, and so the upper bound of the setting's accepted range.
TLS_MAX_PLAINTEXT_RECORD = 16384
LARGEST_CLAMP = TLS_MAX_PLAINTEXT_RECORD
MIB = 1024 * 1024
# Dynamic sizing restarts with small records after one second without writes.
IDLE_PAST_RESET = 2.0
NO_IDLE = 0.0


@dataclass(frozen=True)
class SizingCase:
    description: str  # What the case exercises.
    max_record: int  # The configured proxy.config.ssl.max_record_size.
    body_length: int  # Response body length in bytes.
    second_request_after: float | None = None  # Idle seconds before a second request on the connection, if any.


SIZING_CASES = (
    SizingCase("fixed clamp", 4096, MIB),
    SizingCase("largest fixed clamp", LARGEST_CLAMP, MIB),
    SizingCase("default sizing", RECORD_DEFAULT, MIB),
    SizingCase("dynamic sizing restarts small after an idle period", DYNAMIC, 2 * MIB, IDLE_PAST_RESET),
    SizingCase("dynamic sizing stays large without an idle period", DYNAMIC, 2 * MIB, NO_IDLE),
)


@dataclass(frozen=True)
class RangeCase:
    description: str  # What the case exercises.
    configured: int  # The value written to records.yaml.
    effective: int  # The value Traffic Server should run with.


RANGE_CASES = (
    RangeCase("below the dynamic sentinel is rejected", DYNAMIC - 1, RECORD_DEFAULT),
    RangeCase("smallest fixed clamp is accepted", 1, 1),
    RangeCase("largest fixed clamp is accepted", LARGEST_CLAMP, LARGEST_CLAMP),
    RangeCase("above the largest fixed clamp is rejected", LARGEST_CLAMP + 1, RECORD_DEFAULT),
)


def configure_origin(services: ServiceFactory, *, _body_length: int) -> OriginServer:
    """Create a response large enough to exercise the selected strategy.

    :param _body_length: Test-local body length configured by the test.
    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("server")
    origin.add_response(
        {"headers": "GET /obj HTTP/1.1\r\nHost: ex.test\r\n\r\n"},
        {
            "headers": (
                "HTTP/1.1 200 OK\r\nServer: microserver\r\nConnection: close\r\n"
                f"Cache-Control: max-age=3600\r\nContent-Length: {_body_length}\r\n\r\n"
            ),
            "body": "x" * _body_length,
        },
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _max_record: int, _origin: OriginServer) -> ATS:
    """Configure the requested TLS record-size strategy.

    :param _max_record: Test-local max record configured by the test.
    :param _origin: Test-local origin configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    ats.add_default_ssl_files()
    ats.ssl_multicert_config.add_lines(
        (
            "ssl_multicert:",
            '  - dest_ip: "*"',
            "    ssl_cert_name: server.pem",
            "    ssl_key_name: server.key",
        )
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}")
    ats.records.update({MAX_RECORD: _max_record})
    return ats


def configure_client(services: ServiceFactory, *, _ats: ATS, _case: SizingCase) -> ProcessService:
    """Create the client that inspects TLS records on the wire.

    :param _ats: Test-local ats configured by the test.
    :param _case: The sizing strategy and traffic to check.
    :param services: Factory owning support services and their cleanup.
    """

    if _case.max_record == DYNAMIC:
        options: tuple[str, ...] = ("--dynamic",)
    elif _case.max_record == RECORD_DEFAULT:
        options = ("--default",)
    else:
        options = ("--max-record", str(_case.max_record))
    if _case.second_request_after is not None:
        options += ("--second-request-after", str(_case.second_request_after))
    return services.process(
        "client",
        (
            sys.executable,
            TEST_DIRECTORY / "tls_record_size_client.py",
            "-p",
            str(_ats.https_port),
            "--host",
            "ex.test",
            "--path",
            "/obj",
            *options,
            "--expect-bytes",
            str(_case.body_length),
        ),
    )


def verify_effective_max_record(ats: ATS, expected: int) -> None:
    """Verify Traffic Server runs with the expected proxy.config.ssl.max_record_size.

    :param ats: Running Traffic Server instance.
    :param expected: The value the record should hold.
    """

    result = ats.traffic_ctl("config", "get", MAX_RECORD)
    assert result.returncode == 0, result.output
    assert f"{MAX_RECORD}: {expected}" in result.stdout.splitlines(), result.output


@pytest.mark.parametrize("case", SIZING_CASES, ids=lambda case: case.description)
def test_tls_record_size(ats_factory: ATSFactory, services: ServiceFactory, case: SizingCase) -> None:
    """TLS records follow the configured default, fixed or dynamic sizing strategy.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param case: The sizing strategy and traffic to check.
    """
    _origin = configure_origin(services, _body_length=case.body_length)
    _ats = configure_ats(ats_factory, _max_record=case.max_record, _origin=_origin)
    _client = configure_client(services, _ats=_ats, _case=case)

    _origin.start()
    _ats.start()
    verify_effective_max_record(_ats, case.max_record)
    result = _client.run(timeout=60)
    assert result.returncode == 0, result.output
    assert "PASS: application-data records follow the configured sizing strategy" in result.output


@pytest.mark.parametrize("case", RANGE_CASES, ids=lambda case: case.description)
def test_max_record_size_range(ats_factory: ATSFactory, case: RangeCase) -> None:
    """Values outside the accepted range fall back to the default.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param case: The configured value and the value Traffic Server should run with.
    """
    ats = ats_factory.create("ts")
    ats.records.update({MAX_RECORD: case.configured})
    ats.start()
    verify_effective_max_record(ats, case.effective)
