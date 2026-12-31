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
"""HTTP origin that answers every request with its request headers, each returned as an Echo-<name> response header."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class EchoHandler(BaseHTTPRequestHandler):
    """Return the request's header fields as response header fields."""

    protocol_version = "HTTP/1.1"

    def do_GET(self) -> None:
        """Answer with an empty body and an Echo- field for each request field."""

        self.send_response(200)
        for name, value in self.headers.items():
            self.send_header(f"Echo-{name}", value)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()


def main() -> None:
    """Serve on the port given on the command line until stopped."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="TCP port to listen on at 127.0.0.1")
    arguments = parser.parse_args()
    ThreadingHTTPServer(("127.0.0.1", arguments.port), EchoHandler).serve_forever()


if __name__ == "__main__":
    main()
