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

import socket

import pytest

from tools.uranium.services import ATS, ATSFactory


def configure_ats(ats_factory: ATSFactory) -> ATS:
    """Configure a forward proxy that allows CONNECT to port 443 only.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    ats.records.update(
        {
            "proxy.config.http.server_ports": str(ats.http_port),
            "proxy.config.http.connect_ports": "443",
            "proxy.config.url_remap.remap_required": 0,
        }
    )
    return ats


@pytest.mark.parametrize(
    "target",
    [
        pytest.param("127.0.0.1:444", id="port not in connect_ports"),
        pytest.param("127.0.0.1:443", id="destination denied by ip_allow.yaml"),
    ],
)
def test_rejected_connect_closes_connection(ats_factory: ATSFactory, target: str) -> None:
    """Data behind a rejected CONNECT must not be answered as a request (RFC 9931, section 8).

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param target: Authority of the CONNECT request.
    """

    ats = configure_ats(ats_factory)
    ats.start()

    response = b""
    with socket.create_connection(("127.0.0.1", ats.http_port), timeout=10) as client:
        client.sendall(
            f"CONNECT {target} HTTP/1.1\r\nHost: {target}\r\n\r\nGET / HTTP/1.1\r\nHost: 127.0.0.1:{ats.http_port}\r\n\r\n".encode()
        )
        while data := client.recv(4096):
            response += data

    assert response.startswith(b"HTTP/1.1 403 "), response
    assert b"\r\nConnection: close\r\n" in response, response
    assert response.count(b"HTTP/1.1 ") == 1, response
