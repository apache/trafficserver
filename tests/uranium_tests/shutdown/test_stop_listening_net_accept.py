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
"""SIGTERM must close a plugin's TSNetAccept() listener cleanly when listeners are closed on shutdown."""

import signal
import socket
import time

import pytest

from tools.uranium.services import ATS, ServiceFactory, wait_for_file_lines


def connect(port: int) -> bool:
    """Open and close one connection to the plugin listener.

    :param port: The plugin listener's port.
    :returns: Whether the connection was accepted.
    """
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=10):
            return True
    except ConnectionRefusedError:
        return False


def wait_for_refusal(port: int, timeout: float) -> bool:
    """Wait for the plugin listener to stop accepting connections.

    :param port: The plugin listener's port.
    :param timeout: Seconds to wait.
    :returns: Whether a connection was refused before the timeout.
    """
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not connect(port):
            return True
        time.sleep(0.1)
    return False


@pytest.mark.parametrize("cancel_first", [False, True], ids=["listening", "cancelled"])
def test_stop_listening_closes_net_accept(ats: ATS, services: ServiceFactory, cancel_first: bool) -> None:
    """Traffic Server closes a TSNetAccept() listener on SIGTERM and exits cleanly.

    :param ats: Proxy whose expected exit is explicitly awaited.
    :param services: Factory that allocates the plugin listener port.
    :param cancel_first: Whether the plugin cancels its accept action before SIGTERM, so shutdown meets an
        acceptor that has already gone.
    """
    port = services.allocate_port()
    ats.copy_custom_plugin("{AtsTestPluginsDir}/net_accept_stop.so")
    ats.plugin_config.add_line(f"net_accept_stop.so {port}" + (" cancel" if cancel_first else ""))
    ats.records.update(
        {
            "proxy.config.restart.stop_listening": 1,
            "proxy.config.stop.shutdown_timeout": 3,
        }
    )
    ats.start()

    assert connect(port)
    wait_for_file_lines(ats.diags_log, r"net_accept_stop.*accepted connection", 1, timeout=10)
    if cancel_first:
        wait_for_file_lines(ats.diags_log, r"net_accept_stop.*cancelled accept action", 1, timeout=10)
        assert wait_for_refusal(port, timeout=10)

    ats.send_signal(signal.SIGTERM)
    if not cancel_first:
        # The drain lasts shutdown_timeout seconds, so a refusal here means the listener closed when SIGTERM arrived.
        assert wait_for_refusal(port, timeout=2)
    ats.wait(timeout=20)
    assert not ats.is_running
    assert ats.return_code == 0
