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

import pytest

from tools.uranium.services import ATS, ATSFactory, CommandResult, Curl, OriginServer, ServiceFactory

INVALID_IPREP = "Invalid IP reputation, disabling it"


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve the request used to increment the reputation buckets.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /test HTTP/1.1\r\nHost: iprep.example.com\r\n\r\n", "body": ""},
        {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n", "body": "OK"},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer, size: int, buckets: int) -> ATS:
    """Configure an SNI limiter with IP reputation from plugin arguments.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param _origin: Test-local origin configured by the test.
    :param size: The ``--iprep_bucketsize`` value.
    :param buckets: The ``--iprep_buckets`` value.
    """

    ats = ats_factory.create("ts", enable_tls=True)
    if not ats.plugin_exists("rate_limit.so"):
        pytest.skip("rate_limit.so is required")
    ats.plugin_config.add_line(
        f"rate_limit.so SNI=iprep.example.com --limit=100 --iprep_buckets={buckets} --iprep_bucketsize={size}"
    )
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "rate_limit",
            "proxy.config.http.insert_response_via_str": 0,
            "proxy.config.url_remap.remap_required": 0,
        }
    )
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}/")
    return ats


def request(*, _ats: ATS, _curl: Curl) -> CommandResult:
    """Open a fresh TLS connection with the limiter's SNI.

    :param _ats: Test-local ats configured by the test.
    :param _curl: Test-local curl configured by the test.
    """

    return _curl.run(
        (
            f"--silent --insecure --output /dev/null --write-out '%{{http_code}}' --resolve "
            f"'iprep.example.com:{_ats.https_port}:127.0.0.1' "
            f"'https://iprep.example.com:{_ats.https_port}/test'"
        ),
    )


# Size 4 with 5 buckets is the smallest accepted size, leaving a single-entry last bucket.
@pytest.mark.parametrize(("size", "buckets"), [(10, 5), (4, 5)])
def test_rate_limit_iprep_args(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, size: int, buckets: int) -> None:
    """Valid IP-reputation sizes are accepted and the buckets take updates.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param size: The ``--iprep_bucketsize`` value.
    :param buckets: The ``--iprep_buckets`` value.
    """
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin, size=size, buckets=buckets)

    _origin.start()
    _ats.start()
    for _ in range(3):
        result = request(_ats=_ats, _curl=curl)
        assert result.returncode == 0, result.output
        assert result.stdout == "200", result.output
    diags = _ats.diags_log.read_text(errors="replace")
    assert f"IP-reputation enabled with {buckets} buckets" in _ats.traffic_out.read_text(errors="replace")
    assert INVALID_IPREP not in diags
    assert "FATAL" not in diags


# One case per clause of the sizing guard in SieveLru::initialize().
@pytest.mark.parametrize(("size", "buckets"), [(3, 5), (31, 5), (10, 0)])
def test_rate_limit_iprep_args_invalid(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, size: int, buckets: int
) -> None:
    """IP-reputation sizes the buckets cannot be derived from leave the filter disabled.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    :param size: The ``--iprep_bucketsize`` value.
    :param buckets: The ``--iprep_buckets`` value.
    """
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin, size=size, buckets=buckets)
    _ats.allow_errors(INVALID_IPREP)

    _origin.start()
    _ats.start()
    result = request(_ats=_ats, _curl=curl)
    assert result.returncode == 0, result.output
    assert result.stdout == "200", result.output
    diags = _ats.diags_log.read_text(errors="replace")
    assert INVALID_IPREP in diags
    assert "IP-reputation enabled" not in _ats.traffic_out.read_text(errors="replace")
    assert "FATAL" not in diags
