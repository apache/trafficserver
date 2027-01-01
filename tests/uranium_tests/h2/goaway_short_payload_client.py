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
'''HTTP/2 client that sends a short GOAWAY with a PING behind it in one write.

The two frames reach ATS in the same read, so the session read buffer holds
eight octets at the GOAWAY payload offset whatever length the GOAWAY claims.
Only the frame header length tells ATS the payload is short.
'''

import argparse
import socket
import sys
from typing import List, Optional, Tuple

CONNECTION_PREFACE = b'PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'

FRAME_TYPE_SETTINGS = 0x04
FRAME_TYPE_PING = 0x06
FRAME_TYPE_GOAWAY = 0x07

FLAG_ACK = 0x01

# A Last-Stream-ID of 7 and ENHANCE_YOUR_CALM, truncated to the length under
# test. Both fields are non-zero, so neither can be mistaken for one built
# from the PING header that follows a short payload.
GOAWAY_FIXED_FIELDS = bytes([0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x0B])


def make_frame(frame_type: int, flags: int = 0, stream_id: int = 0, payload: bytes = b'') -> bytes:
    '''Serialize an HTTP/2 frame.

    :param frame_type: The frame type.
    :param flags: The frame flags.
    :param stream_id: The stream the frame belongs to.
    :param payload: The frame payload.
    :return: The serialized frame.
    '''
    return len(payload).to_bytes(3, 'big') + bytes([frame_type, flags]) + (stream_id & 0x7FFFFFFF).to_bytes(4, 'big') + payload


def read_exact(sock: socket.socket, size: int) -> bytes:
    '''Read exactly @a size bytes from @a sock.

    :param sock: The socket to read from.
    :param size: The number of bytes to read.
    :return: The bytes read.
    '''
    chunks: List[bytes] = []
    remaining = size
    while remaining > 0:
        chunk = sock.recv(remaining)
        if not chunk:
            raise EOFError('socket closed')
        chunks.append(chunk)
        remaining -= len(chunk)
    return b''.join(chunks)


def read_frame(sock: socket.socket) -> Tuple[int, int, int, bytes]:
    '''Read a single HTTP/2 frame from @a sock.

    :param sock: The socket to read from.
    :return: The frame type, flags, stream id, and payload.
    '''
    header = read_exact(sock, 9)
    length = int.from_bytes(header[0:3], 'big')
    frame_type = header[3]
    flags = header[4]
    stream_id = int.from_bytes(header[5:9], 'big') & 0x7FFFFFFF
    payload = read_exact(sock, length)
    return frame_type, flags, stream_id, payload


def complete_handshake(sock: socket.socket) -> None:
    '''Exchange the connection preface and SETTINGS frames.

    :param sock: The socket to handshake on.
    '''
    sock.sendall(CONNECTION_PREFACE)
    sock.sendall(make_frame(FRAME_TYPE_SETTINGS))

    acked_peer_settings = False
    received_settings_ack = False
    while not (acked_peer_settings and received_settings_ack):
        frame_type, flags, _, _ = read_frame(sock)
        if frame_type != FRAME_TYPE_SETTINGS:
            continue
        if flags & FLAG_ACK:
            received_settings_ack = True
        else:
            sock.sendall(make_frame(FRAME_TYPE_SETTINGS, FLAG_ACK, 0))
            acked_peer_settings = True


def read_goaway(sock: socket.socket) -> Optional[Tuple[int, int]]:
    '''Read frames until ATS sends a GOAWAY or ends the connection.

    :param sock: The socket to read from.
    :return: The GOAWAY last stream id and error code, or None if the
        connection ended without one.
    '''
    while True:
        try:
            frame_type, _, _, payload = read_frame(sock)
        except (EOFError, OSError):
            return None
        if frame_type == FRAME_TYPE_GOAWAY:
            return int.from_bytes(payload[0:4], 'big') & 0x7FFFFFFF, int.from_bytes(payload[4:8], 'big')


def run(args: argparse.Namespace) -> int:
    '''Send the short GOAWAY and report what ATS answers with.

    :param args: The parsed command line arguments.
    :return: The process exit code.
    '''
    with socket.create_connection(('127.0.0.1', args.ats_port), timeout=args.socket_timeout) as sock:
        try:
            complete_handshake(sock)
        except (EOFError, OSError) as e:
            print(f'FAIL: the handshake did not complete: {type(e).__name__}: {e}', file=sys.stderr)
            return 1

        length = args.goaway_payload_length
        payload = GOAWAY_FIXED_FIELDS[:length]
        print(f'sending GOAWAY with a {len(payload)} octet payload and a PING behind it')
        sock.sendall(make_frame(FRAME_TYPE_GOAWAY, 0, 0, payload) + make_frame(FRAME_TYPE_PING, 0, 0, bytes(8)))

        goaway = read_goaway(sock)

    if goaway is None:
        print('closed without GOAWAY')
    else:
        last_stream_id, error_code = goaway
        print(f'GOAWAY error_code={error_code} last_stream_id={last_stream_id}')
    return 0


def parse_args() -> argparse.Namespace:
    '''Parse the command line arguments.

    :return: The parsed arguments.
    '''
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ats_port', type=int, help='ATS cleartext HTTP/2 port')
    parser.add_argument('goaway_payload_length', type=int, help='octets of GOAWAY payload to send')
    parser.add_argument('--socket-timeout', type=float, default=15.0, help='socket timeout in seconds')
    return parser.parse_args()


def main() -> int:
    return run(parse_args())


if __name__ == '__main__':
    raise SystemExit(main())
