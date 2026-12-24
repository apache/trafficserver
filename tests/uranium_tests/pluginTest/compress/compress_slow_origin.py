#!/usr/bin/env python3
"""Origin server that sends a large, cacheable, uncompressed JSON body.

The response has no Vary header, so a later request that accepts br or gzip
is served from the stored identity object through a compress.so transform.
"""

#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
"""An origin that waits before it sends a compressible response."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import time

BODY = b'{"key": "value"}' * 256
DELAY = 0.0


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self) -> None:
        time.sleep(DELAY)
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(BODY)))
        self.end_headers()
        self.wfile.write(BODY)

    def log_message(self, *args: object) -> None:
        pass


def main() -> None:
    global DELAY
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, required=True, help="Port to listen on")
    parser.add_argument("--delay", type=float, required=True, help="Seconds to wait before the response")
    args = parser.parse_args()
    DELAY = args.delay
    ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
