"""Send an HTTP/2 response that reaches ATS together with the end of the connection."""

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
import ssl

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import StreamEnded

from origin_lifecycle import OriginLifecycle, send_bytes


def serve_connection(tls: ssl.SSLSocket, body: bytes, cut: int) -> None:
    """Answer one request and end the connection at once.

    :param tls: Accepted connection.
    :param body: Response body.
    :param cut: Number of bytes to leave off the end of the response frames.
    """
    assert tls.selected_alpn_protocol() == "h2", "ATS did not negotiate HTTP/2 with the origin"
    connection = H2Connection(config=H2Configuration(client_side=False, header_encoding="utf-8"))
    # Hold the SETTINGS frame back until the response, so that ATS has an ACK to
    # write on the connection when it reads the response.
    connection.initiate_connection()
    stream_id = None
    while stream_id is None:
        data = tls.recv(65535)
        assert data, "ATS closed the connection before it sent a request"
        stream_id = next((event.stream_id for event in connection.receive_data(data) if isinstance(event, StreamEnded)), None)
    connection.send_headers(stream_id, [(":status", "200"), ("content-length", str(len(body)))])
    for offset in range(0, len(body), connection.max_outbound_frame_size):
        connection.send_data(stream_id, body[offset : offset + connection.max_outbound_frame_size])
    connection.end_stream(stream_id)

    wire = connection.data_to_send()
    # Cork the socket so that the FIN leaves with the response. ATS then finds both
    # in one read, whatever the timing.
    tls.setsockopt(socket.IPPROTO_TCP, socket.TCP_CORK, 1)
    send_bytes(tls, wire[: len(wire) - cut])
    tls.shutdown(socket.SHUT_WR)
    # Read until ATS closes. Closing with unread input would reset the connection.
    try:
        while tls.recv(65535):
            pass
    except ConnectionResetError:
        pass


def main() -> None:
    """Serve requests until the test asks the origin to stop."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("body_size", type=int)
    parser.add_argument("cut", type=int)
    parser.add_argument("port", type=int)
    parser.add_argument("certificate")
    parser.add_argument("private_key")
    parser.add_argument("stop_file")
    args = parser.parse_args()

    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(args.certificate, args.private_key)
    context.set_alpn_protocols(["h2"])
    lifecycle = OriginLifecycle(args.stop_file)
    served = 0
    with socket.create_server(("127.0.0.1", args.port)) as listener:
        listener.settimeout(0.2)
        while not lifecycle.stopped:
            try:
                plain, _ = listener.accept()
            except TimeoutError:
                continue
            plain.settimeout(5)
            try:
                tls = context.wrap_socket(plain, server_side=True)
            except (ssl.SSLError, OSError):
                # Ignore the readiness probe.
                plain.close()
                continue
            with tls:
                serve_connection(tls, b"x" * args.body_size, args.cut)
            served += 1
    print(f"served={served}", flush=True)
    lifecycle.complete()


if __name__ == "__main__":
    main()
