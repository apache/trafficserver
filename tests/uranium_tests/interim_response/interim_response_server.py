#!/usr/bin/env python3
"""A server that replies with one interim (1xx) response before the 200 OK."""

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

import argparse
from http_utils import wait_for_headers_complete
import socket
import sys
import time


def parse_args() -> argparse.Namespace:
    '''Parse command line arguments.
    :return: The parsed command line arguments.
    '''
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address", help="Address to listen on")
    parser.add_argument("port", type=int, default=8080, help="The port to listen on")
    parser.add_argument("--status", type=int, required=True, help="The interim status code to send before the 200 OK")
    return parser.parse_args()


def get_listening_socket(address: str, port: int) -> socket.socket:
    """Create a listening socket.

    :param address: The address to listen on.
    :param port: The port to listen on.
    :returns: A listening socket.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((address, port))
    sock.listen(1)
    return sock


def send_responses(sock: socket.socket, status: int) -> None:
    """Send the interim response, then the final response.

    :param sock: The socket to write to.
    :param status: The interim status code.
    """
    response = f'HTTP/1.1 {status} Interim\r\nX-Interim: {status}\r\n\r\n'
    print(f'Sending:\n{response}')
    sock.sendall(response.encode("utf-8"))
    # The pause puts the final response in a different read of the proxy.
    time.sleep(0.1)
    response = 'HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n'
    print(f'Sending:\n{response}')
    sock.sendall(response.encode("utf-8"))
    time.sleep(0.1)
    body = b'10bytebody'
    print(f'Sending body:\n{body.decode()}')
    sock.sendall(body)


def main() -> int:
    '''Start the server that replies with an interim response.
    :return: The exit status of the server.
    '''
    args = parse_args()

    with get_listening_socket(args.address, args.port) as listening_sock:
        print(f"Listening on {args.address}:{args.port}")

        read_bytes: bytes = b""
        while len(read_bytes) == 0:
            with listening_sock.accept()[0] as sock:
                read_bytes = wait_for_headers_complete(sock)
                if len(read_bytes) == 0:
                    # This is probably the port readiness check. Try again.
                    print("No bytes read on this connection. Trying again.")
                    continue

                send_responses(sock, args.status)
    return 0


if __name__ == "__main__":
    sys.exit(main())
