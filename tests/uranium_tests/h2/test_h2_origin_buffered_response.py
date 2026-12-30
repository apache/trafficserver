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
"""A response ATS has already read survives an error on the origin connection."""

import http.client
import re
import sys
from pathlib import Path

import pytest

from tools.uranium.services import ATSFactory, ServiceFactory

from .origin_test_helpers import configure_h2_origin, finish_origin


# The origin ends its response with an empty DATA frame of 9 bytes. Cutting 100 bytes
# also takes the end of the DATA frame that holds the body.
@pytest.mark.parametrize(
    "body_size,cut",
    [pytest.param(7, 0, id="small"), pytest.param(12000, 0, id="large"), pytest.param(12000, 100, id="incomplete-frame")],
)
def test_h2_origin_buffered_response(ats_factory: ATSFactory, services: ServiceFactory, body_size: int, cut: int) -> None:
    """Deliver what ATS has read when the connection fails while it pauses between the HEADERS and DATA frames.

    :param ats_factory: Proxy factory.
    :param services: Custom origin factory.
    :param body_size: Response body size in bytes.
    :param cut: Number of bytes the origin leaves off the end of its response frames.
    """
    port = services.allocate_port()
    ats = configure_h2_origin(ats_factory, port)
    stop = ats.run_directory / "stop-origin"
    ssl = Path(__file__).parents[2] / "tools/ssl"
    origin = services.process(
        "origin",
        [
            sys.executable,
            Path(__file__).with_name("buffered_response_origin.py"),
            str(body_size),
            str(cut),
            str(port),
            ssl / "server.pem",
            ssl / "server.key",
            stop,
        ],
        ready_port=port,
    )
    origin.stdout.contains("served=1", "ATS should send the request once")
    origin.start()
    ats.start()

    client = http.client.HTTPConnection("127.0.0.1", ats.http_port, timeout=10)
    client.request("GET", "/")
    response = client.getresponse()
    assert response.status == 200
    if cut:
        # The missing bytes will never arrive, so ATS must fail the response and not wait for them.
        with pytest.raises(http.client.IncompleteRead):
            response.read()
    else:
        assert response.read() == b"x" * body_size
    client.close()

    finish_origin(services, origin, stop)
    ats.stop()
    # Without the pause the test does not reach the code it covers.
    assert re.search(r"processing [1-9]\d* buffered bytes before closing", ats.traffic_out.read_text(errors="replace"))
