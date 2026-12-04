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
"""An origin that accepts each TCP connection and resets it at once.

A TLS client sees its handshake fail after the connection opened. Each accepted connection is
counted in a file, so a test can tell whether a request really reached the origin.
"""

import argparse
import socket
import struct
from pathlib import Path


def main() -> None:
    """Accept and reset connections until killed."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="TCP port to listen on")
    parser.add_argument("count_file", type=Path, help="file that holds the number of connections accepted")
    args = parser.parse_args()

    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", args.port))
    listener.listen(16)
    accepted = 0
    args.count_file.write_text("0")
    while True:
        connection, _ = listener.accept()
        accepted += 1
        args.count_file.write_text(str(accepted))
        # A zero linger time makes close() send a reset rather than a FIN.
        connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        connection.close()


if __name__ == "__main__":
    main()
