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
"""Closing the listeners on SIGTERM must not crash a dedicated accept thread that is blocked in accept()."""

import signal
import socket
import time

import pytest
from tools.uranium.services import ATS, wait_for_file_lines

SHUTDOWN_TIMEOUT = 3


@pytest.mark.parametrize("accept_threads", [1, 2])
def test_stop_listening_with_accept_threads(ats: ATS, accept_threads: int) -> None:
    """Connect after the listeners close, until a connection is refused, and expect a clean exit.

    Closing the listen socket does not wake a thread blocked in accept(), so the next connection does. That thread must
    find its acceptor still allocated and leave its loop.

    :param ats: Proxy whose expected exit is explicitly awaited.
    :param accept_threads: Value of proxy.config.accept_threads.
    """
    ats.records.update(
        {
            "proxy.config.accept_threads": accept_threads,
            "proxy.config.restart.stop_listening": 1,
            "proxy.config.stop.shutdown_timeout": SHUTDOWN_TIMEOUT,
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "server",
            # With the default defer_accept, Linux holds a connection that sends no data in the kernel, so it never wakes
            # the accept thread.
            "proxy.config.net.defer_accept": 0,
        }
    )
    ats.start()
    ats.send_signal(signal.SIGTERM)
    # Logged after stop_HttpProxyServer() returns.
    wait_for_file_lines(ats.traffic_out, f"received exit signal, shutting down in {SHUTDOWN_TIMEOUT}secs", 1)
    deadline = time.monotonic() + 2
    while True:
        try:
            socket.create_connection(("127.0.0.1", ats.http_port), timeout=2).close()
        except ConnectionRefusedError:
            break
        assert time.monotonic() < deadline, "the proxy still accepts connections after the listeners closed"
        time.sleep(0.1)
    ats.wait(timeout=20)
    assert not ats.is_running
