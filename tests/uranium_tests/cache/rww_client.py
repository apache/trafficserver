#!/usr/bin/env python3
'''An HTTP/1.1 client that either reads the whole response or abandons it.'''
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
import socket
import signal
import struct
import sys

READ_PART_MARKER = 'Holding the response after body bytes:'


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port', type=int, help='The proxy port to connect to.')
    parser.add_argument('host', help='The Host header to send.')
    parser.add_argument('path', help='The request path.')
    parser.add_argument(
        '--abort-after', type=int, help='Body bytes to read before holding the response until the process is stopped.'
    )
    parser.add_argument('--range', help='The byte range to request, such as 0-99.')
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    range_header = ''
    if args.range:
        range_header = f'Range: bytes={args.range}\r\n'
    with socket.create_connection(('127.0.0.1', args.port)) as connection:
        connection.sendall(f'GET {args.path} HTTP/1.1\r\nHost: {args.host}\r\n{range_header}\r\n'.encode())
        received = b''
        while b'\r\n\r\n' not in received:
            chunk = connection.recv(65536)
            if not chunk:
                print('Connection closed before the response header was complete.', flush=True)
                return 1
            received += chunk
        header, body = received.split(b'\r\n\r\n', 1)
        # The status line, then the header fields, so a test can check either.
        print(header.decode(errors='replace'), flush=True)
        body_bytes = len(body)

        if args.abort_after is not None:
            while body_bytes < args.abort_after:
                chunk = connection.recv(65536)
                if not chunk:
                    break
                body_bytes += len(chunk)
            # Reset rather than close once stopped, so the proxy sees the abort without having to write first.
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            print(f'{READ_PART_MARKER} {body_bytes}', flush=True)
            signal.pause()

        content_length = 0
        for line in header.split(b'\r\n')[1:]:
            name, _, value = line.partition(b':')
            if name.strip().lower() == b'content-length':
                content_length = int(value)
        while body_bytes < content_length and (chunk := connection.recv(65536)):
            body_bytes += len(chunk)
        print(f'BODY_BYTES={body_bytes}', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
