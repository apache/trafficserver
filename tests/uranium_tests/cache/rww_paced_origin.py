#!/usr/bin/env python3
'''An origin that sends the start of a large body, pauses, then sends the rest.

The pause leaves the cache write open long enough for a read-while-writer
reader to attach and for the writer's client to disconnect.
'''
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
import socketserver
import sys
import time

REQUEST_RECEIVED = 'Received request'
SENDING_REST = 'Sending the rest of the body'


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port', type=int, help='The port to listen on.')
    parser.add_argument('--body-size', type=int, required=True, help='Bytes in the response body.')
    parser.add_argument('--first-part-size', type=int, required=True, help='Bytes sent before the pause.')
    parser.add_argument('--pause', type=float, required=True, help='Seconds to wait before sending the rest of the body.')
    return parser.parse_args()


class PacedHandler(socketserver.StreamRequestHandler):
    args: argparse.Namespace

    def handle(self) -> None:
        request_line = self.rfile.readline()
        # Readiness probes connect and close without sending a request.
        if not request_line:
            return
        while self.rfile.readline() not in (b'\r\n', b''):
            pass
        print(f'{REQUEST_RECEIVED}: {request_line.decode(errors="replace").strip()}', flush=True)

        self.wfile.write(
            b'HTTP/1.1 200 OK\r\n'
            b'Content-Type: application/octet-stream\r\n'
            b'Cache-Control: max-age=300\r\n'
            b'Content-Length: ' + str(self.args.body_size).encode() + b'\r\n'
            b'Connection: close\r\n'
            b'\r\n'
        )
        self.wfile.write(b'a' * self.args.first_part_size)
        self.wfile.flush()
        time.sleep(self.args.pause)
        print(SENDING_REST, flush=True)
        self.wfile.write(b'b' * (self.args.body_size - self.args.first_part_size))
        self.wfile.flush()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main() -> int:
    PacedHandler.args = parse_args()
    with Server(('127.0.0.1', PacedHandler.args.port), PacedHandler) as server:
        print(f'Listening on port {PacedHandler.args.port}', flush=True)
        server.serve_forever()
    return 0


if __name__ == '__main__':
    sys.exit(main())
