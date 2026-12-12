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
"""An HTTP/1.1 origin that answers every request with a chunked response.

A request for ``/<anything>/<size>/<name>`` is answered with ``size`` body
bytes, sent as chunks. The response is sent as soon as the request headers are
read, before any request body, so that it can finish while Traffic Server is
still forwarding that body. The origin then reads the request body the headers
announced and prints one line per request::

    request <path> <framing> <outcome> <body bytes>

``framing`` is ``none``, ``chunked`` or ``content-length``. ``outcome`` is
``complete`` when the announced body was read in full, ``closed`` when Traffic
Server closed the connection before finishing it, as it does when a response
arrives before the request body is sent, or ``stalled`` when the body neither
finished nor was abandoned: Traffic Server sent the next request on the
connection instead, or nothing within BODY_TIMEOUT_SECONDS. The origin closes
the connection after any outcome but ``complete``.
"""

from __future__ import annotations

import argparse
import asyncio

# How long to wait for a request body the headers announced. A body that
# Traffic Server announces but never sends otherwise holds the connection.
BODY_TIMEOUT_SECONDS = 3

CHUNK_SIZE = 4096


class StalledBody(Exception):
    """The connection carried something other than the rest of the announced body."""


async def read_chunked_body(reader: asyncio.StreamReader) -> int:
    """Read a chunked request body and return its decoded length."""
    length = 0
    while True:
        size_line = await reader.readline()
        if not size_line:
            raise asyncio.IncompleteReadError(b"", None)
        try:
            size = int(size_line.split(b";", 1)[0].strip(), 16)
        except ValueError:
            # Typically the next request, sent on a connection whose previous
            # request announced a body that never followed.
            raise StalledBody()
        if size == 0:
            # Skip any trailer fields up to the blank line that ends the body.
            while (line := await reader.readline()) not in (b"\r\n", b"\n"):
                if not line:
                    raise asyncio.IncompleteReadError(b"", None)
            return length
        await reader.readexactly(size + 2)
        length += size


def chunked_response(size: int) -> bytes:
    chunks = []
    for offset in range(0, size, CHUNK_SIZE):
        length = min(CHUNK_SIZE, size - offset)
        chunks.append(b"%x\r\n%s\r\n" % (length, b"x" * length))
    return b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nCache-Control: no-store\r\n\r\n" + b"".join(chunks) + b"0\r\n\r\n"


async def handle(reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
    try:
        while True:
            try:
                head = await reader.readuntil(b"\r\n\r\n")
            except (asyncio.IncompleteReadError, ConnectionError):
                return
            lines = head.decode("latin-1").split("\r\n")
            path = lines[0].split(" ")[1]
            fields = {}
            for line in lines[1:]:
                if ":" in line:
                    name, value = line.split(":", 1)
                    fields[name.strip().lower()] = value.strip().lower()

            segments = path.split("/")
            size = int(segments[2]) if len(segments) > 2 and segments[2].isdigit() else 0
            writer.write(chunked_response(size))
            await writer.drain()

            framing = "none"
            body_length = 0
            outcome = "complete"
            try:
                if "chunked" in fields.get("transfer-encoding", ""):
                    framing = "chunked"
                    body_length = await asyncio.wait_for(read_chunked_body(reader), BODY_TIMEOUT_SECONDS)
                elif "content-length" in fields:
                    framing = "content-length"
                    body_length = int(fields["content-length"])
                    await asyncio.wait_for(reader.readexactly(body_length), BODY_TIMEOUT_SECONDS)
            except (asyncio.IncompleteReadError, ConnectionError):
                outcome = "closed"
            except (asyncio.TimeoutError, StalledBody):
                outcome = "stalled"
            print(f"request {path} {framing} {outcome} {body_length}", flush=True)
            if outcome != "complete":
                return
    finally:
        writer.close()


async def serve(port: int) -> None:
    server = await asyncio.start_server(handle, "127.0.0.1", port)
    async with server:
        await server.serve_forever()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, required=True, help="Port to listen on")
    args = parser.parse_args()
    asyncio.run(serve(args.port))


if __name__ == "__main__":
    main()
