#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under
#  the Apache License, Version 2.0 (the "License"); you may not use
#  this file except in compliance with the License.  You may obtain
#  a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Connect to an HTTP/3 server twice, offering the first connection's session ticket on the second.

Prints a line for each step, and exits with a non-zero status if the first connection gets no ticket or the
second does not resume the session.
"""

from __future__ import annotations

import argparse
import asyncio
import ssl
import sys

from aioquic.asyncio.client import connect
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.h3.connection import H3_ALPN
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.events import HandshakeCompleted, QuicEvent
from aioquic.quic.packet import QuicProtocolVersion
from aioquic.tls import SessionTicket

# Seconds to wait for the server's session ticket, which it sends after the handshake.
TICKET_TIMEOUT = 10
# Seconds without progress before a connection gives up, well within the time the test harness gives this script.
IDLE_TIMEOUT = 10


class ResumptionRecorder(QuicConnectionProtocol):
    """A connection that records whether its handshake resumed a session."""

    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.session_resumed = False

    def quic_event_received(self, event: QuicEvent) -> None:
        if isinstance(event, HandshakeCompleted):
            self.session_resumed = event.session_resumed
        super().quic_event_received(event)


async def handshake(port: int, server_name: str, ticket: SessionTicket | None) -> tuple[bool, SessionTicket | None]:
    """Complete one QUIC handshake, offering @a ticket if given.

    :param port: UDP port of the server on 127.0.0.1.
    :param server_name: Server name to send in the handshake.
    :param ticket: Session ticket to offer, or None for a full handshake.
    :returns: Whether the session was resumed, and the first ticket the server sent, if any.
    """

    tickets: list[SessionTicket] = []
    received = asyncio.Event()

    def save(new_ticket: SessionTicket) -> None:
        tickets.append(new_ticket)
        received.set()

    configuration = QuicConfiguration(
        is_client=True,
        alpn_protocols=H3_ALPN,
        server_name=server_name,
        verify_mode=ssl.CERT_NONE,
        session_ticket=ticket,
        idle_timeout=IDLE_TIMEOUT,
        supported_versions=[QuicProtocolVersion.VERSION_1],
    )
    async with connect(
        "127.0.0.1", port, configuration=configuration, create_protocol=ResumptionRecorder, session_ticket_handler=save
    ) as client:
        resumed = client.session_resumed
        if ticket is None:
            try:
                await asyncio.wait_for(received.wait(), TICKET_TIMEOUT)
            except TimeoutError:
                pass
    return resumed, tickets[0] if tickets else None


async def main() -> int:
    """Run both handshakes and report the result."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="UDP port of the server on 127.0.0.1")
    parser.add_argument("--server-name", default="foo.com", help="server name to send in the handshake")
    args = parser.parse_args()

    _, ticket = await handshake(args.port, args.server_name, None)
    if ticket is None:
        print("first connection received no session ticket")
        return 1
    print("first connection received a session ticket")
    resumed, _ = await handshake(args.port, args.server_name, ticket)
    print(f"second connection resumed the session: {resumed}")
    return 0 if resumed else 1


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
