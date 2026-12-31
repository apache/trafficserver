#!/usr/bin/env python3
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
"""Send a TLS 1.3 ClientHello carrying an inner, or unknown, ECH extension directly, and print the server's first reply.

TLS libraries offer no way to send this, since a client only ever puts the inner extension inside the
encrypted ClientHello. Prints "alert <description>" or "server_hello".
"""

import argparse
import os
import socket
import struct
import sys

ECH_EXTENSION = 0xFE0D
ECH_INNER = 1


def u8_prefixed(data: bytes) -> bytes:
    """Prefix data with its one byte length."""

    return struct.pack(">B", len(data)) + data


def u16_prefixed(data: bytes) -> bytes:
    """Prefix data with its two byte length."""

    return struct.pack(">H", len(data)) + data


def extension(extension_type: int, body: bytes) -> bytes:
    """Encode one ClientHello extension."""

    return struct.pack(">H", extension_type) + u16_prefixed(body)


def client_hello(server_name: str, ech_type: int) -> bytes:
    """Build a TLS 1.3 ClientHello record for server_name with an ECH extension of ech_type."""

    extensions = b"".join(
        (
            extension(0x0000, u16_prefixed(b"\x00" + u16_prefixed(server_name.encode()))),  # server_name
            extension(0x000A, u16_prefixed(struct.pack(">H", 0x001D))),  # supported_groups: x25519
            extension(0x000D, u16_prefixed(struct.pack(">HHH", 0x0403, 0x0804, 0x0401))),  # signature_algorithms
            extension(0x002B, u8_prefixed(struct.pack(">H", 0x0304))),  # supported_versions: TLS 1.3
            extension(0x0033, u16_prefixed(struct.pack(">HH", 0x001D, 32) + os.urandom(32))),  # key_share
            extension(ECH_EXTENSION, bytes((ech_type,))),
        )
    )
    body = (
        struct.pack(">H", 0x0303)
        + os.urandom(32)
        + u8_prefixed(os.urandom(32))
        + u16_prefixed(struct.pack(">H", 0x1301))
        + u8_prefixed(b"\x00")
        + u16_prefixed(extensions)
    )
    handshake = b"\x01" + struct.pack(">I", len(body))[1:] + body
    return b"\x16\x03\x01" + u16_prefixed(handshake)


def receive_exactly(sock: socket.socket, length: int) -> bytes:
    """Read length bytes, or fewer if the server closes first."""

    data = b""
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            break
        data += chunk
    return data


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("port", type=int)
    parser.add_argument("server_name")
    parser.add_argument("--type", type=int, default=ECH_INNER, help="ECHClientHelloType to send")
    args = parser.parse_args()

    with socket.create_connection((args.host, args.port), timeout=10) as sock:
        sock.sendall(client_hello(args.server_name, args.type))
        header = receive_exactly(sock, 5)
        if len(header) < 5:
            print("closed")
            return 0
        content_type = header[0]
        payload = receive_exactly(sock, 2)
        if content_type == 0x15 and len(payload) == 2:
            print(f"alert {payload[1]}")
        elif content_type == 0x16 and payload[:1] == b"\x02":
            print("server_hello")
        else:
            print(f"record {content_type}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
