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
"""Origin for the QUERY redirect test.

/search answers with a 307 response to /target. /target answers with a
cacheable 200 response that names the method of the request.
"""

import http.server
import sys


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def answer(self) -> None:
        length = int(self.headers.get('Content-Length', 0))
        self.rfile.read(length)
        print(f'request method={self.command} path={self.path}', flush=True)
        if self.path == '/search':
            self.send_response(307)
            self.send_header('Location', f'http://127.0.0.1:{self.server.server_port}/target')
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        body = f'{self.command} answer'.encode()
        self.send_response(200)
        self.send_header('Cache-Control', 'max-age=300')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_GET = answer
    do_QUERY = answer

    def log_message(self, format: str, *args: object) -> None:
        pass


def main() -> int:
    http.server.ThreadingHTTPServer(('127.0.0.1', int(sys.argv[1])), Handler).serve_forever()
    return 0


if __name__ == '__main__':
    sys.exit(main())
