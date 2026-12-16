#!/usr/bin/env python3
'''An origin that answers the first request late and every later one at once.

Each response names the request it answers in X-Response, so a client can tell
whether it got the delayed first response or a later one.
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
import threading
import time

REQUEST_RECEIVED = 'Received request'
BODY_SIZE = 100


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port', type=int, help='The port to listen on.')
    parser.add_argument('--first-delay', type=float, required=True, help='Seconds to wait before answering the first request.')
    return parser.parse_args()


class OrderedHandler(socketserver.StreamRequestHandler):
    args: argparse.Namespace
    lock = threading.Lock()
    requests = 0

    def handle(self) -> None:
        request_line = self.rfile.readline()
        # Readiness probes connect and close without sending a request.
        if not request_line:
            return
        while self.rfile.readline() not in (b'\r\n', b''):
            pass
        with OrderedHandler.lock:
            OrderedHandler.requests += 1
            ordinal = OrderedHandler.requests
        print(f'{REQUEST_RECEIVED} {ordinal}: {request_line.decode(errors="replace").strip()}', flush=True)

        if ordinal == 1:
            time.sleep(self.args.first_delay)
            label = b'first-origin'
        else:
            label = b'second-origin'
        self.wfile.write(
            b'HTTP/1.1 200 OK\r\n'
            b'Cache-Control: max-age=300\r\n'
            b'X-Response: ' + label + b'\r\n'
            b'Content-Length: ' + str(BODY_SIZE).encode() + b'\r\n'
            b'Connection: close\r\n'
            b'\r\n' + b'x' * BODY_SIZE
        )
        self.wfile.flush()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main() -> int:
    OrderedHandler.args = parse_args()
    with Server(('127.0.0.1', OrderedHandler.args.port), OrderedHandler) as server:
        print(f'Listening on port {OrderedHandler.args.port}', flush=True)
        server.serve_forever()
    return 0


if __name__ == '__main__':
    sys.exit(main())
