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
"""A GOAWAY too short for its fixed fields is a FRAME_SIZE_ERROR."""

from pathlib import Path
import sys

import pytest

from tools.uranium.services import ATSFactory, ServiceFactory, wait_for_file_lines

# The diags.log line rcv_goaway_frame produces for a short GOAWAY. 0x06 is
# FRAME_SIZE_ERROR.
GOAWAY_BAD_LENGTH = r"HTTP/2 connection error code=0x06 .*goaway bad length"


@pytest.mark.parametrize("payload_length", (0, 4, 7))
def test_http2_goaway_short_payload(payload_length: int, ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Reject a short GOAWAY that arrives with another frame behind it.

    The frame reader the GOAWAY handler copies from spans the whole session
    read buffer, so a frame pipelined behind the GOAWAY supplies the octets
    the short payload lacks and the parser sees a full-length field pair.
    Only the frame header length distinguishes this from a well-formed
    GOAWAY.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param payload_length: Octets of GOAWAY payload the client sends.
    :param services: Factory owning support services and their cleanup.
    """
    ats = ats_factory.create("ts", enable_cache=False)
    ats.allow_errors(GOAWAY_BAD_LENGTH)
    ats.records.update({"proxy.config.http.server_ports": f"{ats.http_port}:proto=http2"})
    ats.remap_config.add_line("map / http://127.0.0.1:1")
    ats.start()

    result = services.process(
        "client",
        [
            sys.executable,
            Path(__file__).with_name("goaway_short_payload_client.py"),
            str(ats.http_port),
            str(payload_length),
        ],
    ).run(timeout=30)

    assert result.returncode == 0, result.output
    assert "GOAWAY error_code=6" in result.stdout, result.output
    wait_for_file_lines(ats.diags_log, GOAWAY_BAD_LENGTH, 1)
