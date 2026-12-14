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
"""Relay TCP connections to a server, holding back the server's first reply.

On each connection, the first data from the server is held for a delay, then sent in two parts
with a pause between them, so a TLS client that receives the first part has to wait for more
handshake data after the delay.
"""

import argparse
import socket
import threading
import time

# Bytes of the held reply sent before the pause: a TLS record header, so the client has to read more.
FIRST_PART = 5
# Seconds between the two parts of the held reply.
PAUSE = 0.5


def pump(source: socket.socket, sink: socket.socket, delay: float) -> None:
    """Copy data from source to sink until source closes.

    :param source: Socket to read from.
    :param sink: Socket to write to.
    :param delay: Seconds to hold the first data read from source before sending it in two parts;
        0 to forward it at once.
    """

    held = delay > 0
    try:
        while data := source.recv(65536):
            if held:
                held = False
                time.sleep(delay)
                sink.sendall(data[:FIRST_PART])
                time.sleep(PAUSE)
                data = data[FIRST_PART:]
            if data:
                sink.sendall(data)
    except OSError:
        pass
    try:
        sink.shutdown(socket.SHUT_WR)
    except OSError:
        pass


def relay(client: socket.socket, server_port: int, delay: float) -> None:
    """Relay one client connection to the server, delaying the server's first reply.

    :param client: Accepted client connection.
    :param server_port: Port of the server on 127.0.0.1.
    :param delay: Seconds to hold the server's first reply.
    """

    with client, socket.create_connection(("127.0.0.1", server_port)) as server:
        for connection in (client, server):
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        upstream = threading.Thread(target=pump, args=(client, server, 0))
        upstream.start()
        pump(server, client, delay)
        upstream.join()


def main() -> None:
    """Accept and relay connections until killed."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="TCP port to listen on")
    parser.add_argument("server_port", type=int, help="port of the server on 127.0.0.1 to relay to")
    parser.add_argument("delay", type=float, help="seconds to hold the server's first reply")
    args = parser.parse_args()

    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", args.port))
    listener.listen(16)
    while True:
        client, _ = listener.accept()
        threading.Thread(target=relay, args=(client, args.server_port, args.delay), daemon=True).start()


if __name__ == "__main__":
    main()
