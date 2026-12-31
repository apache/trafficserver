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
"""OCSP responder over HTTP that answers each POSTed request with a freshly signed response from openssl ocsp."""

import argparse
import subprocess
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class OcspHandler(BaseHTTPRequestHandler):
    """Sign a response to each OCSP request with the responder certificate, from the certificate index."""

    protocol_version = "HTTP/1.1"
    arguments: argparse.Namespace

    def do_POST(self) -> None:
        """Answer the DER request in the body with a DER response, or 400 if openssl cannot answer it."""

        request = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with tempfile.TemporaryDirectory() as directory:
            request_file = Path(directory) / "request.der"
            response_file = Path(directory) / "response.der"
            request_file.write_bytes(request)
            result = subprocess.run(
                [
                    "openssl",
                    "ocsp",
                    "-index",
                    self.arguments.index,
                    "-CA",
                    self.arguments.ca,
                    "-rsigner",
                    self.arguments.rsigner,
                    "-rkey",
                    self.arguments.rkey,
                    "-ndays",
                    "1",
                    "-reqin",
                    request_file,
                    "-respout",
                    response_file,
                ],
                capture_output=True,
                check=False,
            )
            response = response_file.read_bytes() if result.returncode == 0 and response_file.exists() else b""
        self.send_response(200 if response else 400)
        self.send_header("Content-Type", "application/ocsp-response")
        self.send_header("Content-Length", str(len(response)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(response)


def main() -> None:
    """Serve on the port given on the command line until stopped."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="TCP port to listen on at 127.0.0.1")
    parser.add_argument("--index", required=True, help="openssl ca index of the certificates and their status")
    parser.add_argument("--ca", required=True, help="certificate of the CA that issued the certificates")
    parser.add_argument("--rsigner", required=True, help="certificate that signs the responses")
    parser.add_argument("--rkey", required=True, help="private key of the signing certificate")
    OcspHandler.arguments = parser.parse_args()
    ThreadingHTTPServer(("127.0.0.1", OcspHandler.arguments.port), OcspHandler).serve_forever()


if __name__ == "__main__":
    main()
