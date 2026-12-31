#!/usr/bin/env python3
#
#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under
#  the Apache License, Version 2.0 (the "License"); you may not
#  use this file except in compliance with the License.  You may
#  obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Send one HTTP/3 request and report whether the server's policy for the server name let it through.

Prints one line, "status=<code> resumed=<bool>" once a response arrives or "refused error=<code>" if the server closes the
connection first, and exits with status 0 in both cases. With --count-tickets the first line ends in " tickets=<count>".
"""

from __future__ import annotations

import argparse
import asyncio
import dataclasses
import pickle
import ssl
import sys
from pathlib import Path

from aioquic.asyncio.client import connect
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.events import ConnectionTerminated, HandshakeCompleted, QuicEvent
from aioquic.quic.packet import QuicProtocolVersion
from aioquic.tls import SessionTicket
from h3_client import H3_ALPN, H3ClientProtocol, RequestCase

# Seconds to wait for the server's session ticket, which it sends after the handshake.
TICKET_TIMEOUT = 5
# Seconds without progress before the connection gives up, well within the time the test gives this script.
IDLE_TIMEOUT = 10


class PolicyClientProtocol(H3ClientProtocol):
    """A connection that records how its handshake ended."""

    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.was_resumed = False
        self.termination: ConnectionTerminated | None = None

    def quic_event_received(self, event: QuicEvent) -> None:
        if isinstance(event, HandshakeCompleted):
            self.was_resumed = event.session_resumed
        elif isinstance(event, ConnectionTerminated):
            self.termination = event
        super().quic_event_received(event)


async def request(args: argparse.Namespace) -> str:
    """Send the request and describe its outcome.

    A TLS 1.3 client finishes its handshake before the server checks the client certificate, so only a response shows
    that the server accepted the connection.

    :param args: Parsed command line.
    """
    tickets: list[SessionTicket] = []
    received = asyncio.Event()

    def save(ticket: SessionTicket) -> None:
        tickets.append(ticket)
        received.set()

    configuration = QuicConfiguration(
        is_client=True,
        alpn_protocols=H3_ALPN,
        server_name=args.server_name,
        verify_mode=ssl.CERT_NONE,
        idle_timeout=IDLE_TIMEOUT,
        supported_versions=[QuicProtocolVersion.VERSION_1],
    )
    if args.certificate:
        configuration.load_cert_chain(args.certificate, args.certificate.with_suffix(".key"))
    if args.offer_ticket:
        # aioquic offers a ticket only to the server name that issued it, which a client trying to evade a policy would not.
        ticket: SessionTicket = pickle.loads(args.offer_ticket.read_bytes())
        configuration.session_ticket = dataclasses.replace(ticket, server_name=args.server_name)

    client: PolicyClientProtocol | None = None

    def create_protocol(*protocol_args, **protocol_kwargs) -> PolicyClientProtocol:
        nonlocal client
        client = PolicyClientProtocol(*protocol_args, **protocol_kwargs)
        return client

    try:
        async with connect(
            "127.0.0.1", args.port, configuration=configuration, create_protocol=create_protocol, session_ticket_handler=save
        ) as connection:
            response = await connection.request(args.server_name, RequestCase("get", b"GET", "/"))
            if args.save_ticket:
                await asyncio.wait_for(received.wait(), TICKET_TIMEOUT)
                args.save_ticket.write_bytes(pickle.dumps(tickets[0]))
            outcome = f"status={response.status} resumed={connection.was_resumed}"
            if args.count_tickets:
                # The server sends its tickets as the handshake ends, so they have arrived once it answers this.
                await connection.ping()
                outcome += f" tickets={len(tickets)}"
            return outcome
    except (ConnectionError, RuntimeError):
        if client is None or client.termination is None:
            raise
        return f"refused error={client.termination.error_code:#x}"


def main() -> int:
    """Parse the command line, send the request and print its outcome."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="UDP port of the server on 127.0.0.1")
    parser.add_argument("server_name", help="server name to send in the handshake and the request")
    parser.add_argument("--certificate", type=Path, help="client certificate, with its key beside it in a .key file")
    parser.add_argument("--save-ticket", type=Path, help="file to save the server's session ticket to")
    parser.add_argument("--offer-ticket", type=Path, help="file holding a session ticket to offer")
    parser.add_argument("--count-tickets", action="store_true", help="report how many session tickets the server sent")
    print(asyncio.run(request(parser.parse_args())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
