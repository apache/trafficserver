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
"""A keep-alive HTTP/1.1 origin serving cacheable /bulk and /probe bodies of fixed sizes, written as fast as TCP takes them."""

import argparse
import socket
import threading

CHUNK = 1024 * 1024


def serve(conn: socket.socket, sizes: dict[str, int], chunk: bytes) -> None:
    with conn:
        pending = b""
        while True:
            while b"\r\n\r\n" not in pending:
                data = conn.recv(65536)
                if not data:
                    return
                pending += data
            request, _, pending = pending.partition(b"\r\n\r\n")
            path = request.split(b" ", 2)[1].decode().split("?", 1)[0]
            size = sizes.get(path)
            if size is None:
                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                continue
            conn.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {size}\r\nCache-Control: max-age=3600\r\n\r\n".encode())
            view = memoryview(chunk)
            for offset in range(0, size, CHUNK):
                conn.sendall(view[: min(CHUNK, size - offset)])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int)
    parser.add_argument("--bulk-size", type=int, required=True)
    parser.add_argument("--probe-size", type=int, required=True)
    args = parser.parse_args()
    sizes = {"/bulk": args.bulk_size, "/probe": args.probe_size}
    chunk = b"x" * CHUNK
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", args.port))
        listener.listen()
        while True:
            conn, _ = listener.accept()
            threading.Thread(target=serve, args=(conn, sizes, chunk), daemon=True).start()


if __name__ == "__main__":
    main()
