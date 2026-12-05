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
"""HTTP/2 origin that blocks a request body on its stream window, then reopens it by WINDOW_UPDATE and by SETTINGS."""

import argparse
import socket
import ssl
import sys

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import ConnectionTerminated, DataReceived, PingAckReceived, RequestReceived, StreamEnded
from h2.settings import SettingCodes
from origin_lifecycle import OriginLifecycle, send_bytes
from window_client import BLOCK, REDRIVE_LINES

READY = b"ready\0\0\0"
BLOCKED = (b"blocked1", b"blocked2")


def serve_connection(tls_socket: ssl.SSLSocket, body_length: int, lifecycle: OriginLifecycle) -> None:
    """Advertise a BLOCK stream window; each time ATS has used up the window, PING, then reopen it.

    The first reopen is a stream WINDOW_UPDATE of BLOCK; the second raises SETTINGS_INITIAL_WINDOW_SIZE by the rest of
    the body. Each follows a PING ACK with exactly the window received, so ATS's stream window is then 0.

    :param tls_socket: ATS's accepted TLS connection, with h2 negotiated.
    :param body_length: The length of the request body ATS forwards, in bytes.
    :param lifecycle: Tells the origin when the test has finished with it.
    """
    connection = H2Connection(config=H2Configuration(client_side=False, header_encoding="utf-8"))
    connection.initiate_connection()
    connection.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: BLOCK})
    send_bytes(tls_socket, connection.data_to_send())

    reopened = {kind: 0 for kind in REDRIVE_LINES}
    windows = (BLOCK, 2 * BLOCK)  # Bytes received when each reopen is due.
    stream_id = None
    received = 0
    while not lifecycle.stopped:
        try:
            data = tls_socket.recv(65535)
        except TimeoutError:
            continue
        if not data:
            print(f"peer_eof received={received}", flush=True)
            return

        for event in connection.receive_data(data):
            if isinstance(event, ConnectionTerminated):
                print(f"peer_goaway error={event.error_code} received={received}", flush=True)
                return
            if isinstance(event, RequestReceived):
                assert stream_id is None, "a second request"
                stream_id = event.stream_id
                # Once ATS acknowledges this PING it has applied the SETTINGS sent before it.
                connection.ping(READY)
            elif isinstance(event, PingAckReceived):
                if event.ping_data == READY:
                    print("ready", flush=True)
                elif event.ping_data == BLOCKED[0]:
                    assert received == windows[0], f"received {received} bytes, stream window allowed {windows[0]}"
                    connection.increment_flow_control_window(windows[1] - windows[0], stream_id=stream_id)
                    reopened["stream_update"] += 1
                elif event.ping_data == BLOCKED[1]:
                    assert received == windows[1], f"received {received} bytes, stream window allowed {windows[1]}"
                    connection.update_settings({SettingCodes.INITIAL_WINDOW_SIZE: BLOCK + body_length - windows[1]})
                    reopened["settings"] += 1
            elif isinstance(event, DataReceived):
                received += len(event.data)
                for window, token in zip(windows, BLOCKED):
                    if received == window:
                        connection.ping(token)
            elif isinstance(event, StreamEnded):
                assert received == body_length, f"received {received} of {body_length} bytes"
                connection.send_headers(stream_id, [(":status", "200"), ("content-length", "2")])
                connection.send_data(stream_id, b"ok", end_stream=True)
                for kind, count in reopened.items():
                    print(f"reopened {kind}={count}", flush=True)
                print(f"received={received}", flush=True)
        wire = connection.data_to_send()
        if wire:
            send_bytes(tls_socket, wire)


def run_server(port: int, certificate: str, private_key: str, body_length: int, stop_file: str) -> int:
    """Serve until the test asks the origin to stop.

    :param port: The port to listen on.
    :param certificate: The path of the server certificate.
    :param private_key: The path of the certificate's private key.
    :param body_length: The length of the request body ATS forwards, in bytes.
    :param stop_file: The path whose creation tells the origin to stop.
    """
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certificate, private_key)
    context.set_alpn_protocols(["h2"])

    lifecycle = OriginLifecycle(stop_file)
    with socket.create_server(("127.0.0.1", port)) as listener:
        listener.settimeout(0.2)
        while not lifecycle.stopped:
            try:
                plain_socket, _ = listener.accept()
            except TimeoutError:
                continue
            plain_socket.settimeout(5)
            try:
                tls_socket = context.wrap_socket(plain_socket, server_side=True)
            except (ssl.SSLError, TimeoutError) as error:
                # Readiness probes never finish TLS, so this is not a failure on its own.
                print(f"tls_not_established {error!r}", flush=True)
                plain_socket.close()
                continue
            with tls_socket:
                if tls_socket.selected_alpn_protocol() != "h2":
                    raise RuntimeError("ATS did not negotiate HTTP/2 with the origin")
                tls_socket.settimeout(0.2)
                serve_connection(tls_socket, body_length, lifecycle)

    lifecycle.complete()
    return 0


def parse_args() -> argparse.Namespace:
    """Parse command-line arguments."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int)
    parser.add_argument("certificate")
    parser.add_argument("private_key")
    parser.add_argument("body_length", type=int)
    parser.add_argument("stop_file")
    args = parser.parse_args()
    if args.body_length <= 2 * BLOCK:
        parser.error("body_length must leave a SETTINGS reopen after two BLOCKs")
    return args


def main() -> int:
    """Run the test origin."""
    args = parse_args()
    return run_server(args.port, args.certificate, args.private_key, args.body_length, args.stop_file)


if __name__ == "__main__":
    sys.exit(main())
