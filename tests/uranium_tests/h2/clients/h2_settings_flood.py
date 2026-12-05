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
"""Send a burst of empty HTTP/2 SETTINGS frames over TLS and check how ATS answers it.

With --expect acks, exits 0 once ATS has ACKed the preface's SETTINGS and every frame of the burst. With --expect calm,
exits 0 on GOAWAY ENHANCE_YOUR_CALM. Any other GOAWAY, EOF, timeout or socket error exits 1.
"""

import argparse
import sys
import time

from h2_max_settings_per_minute import (
    ENHANCE_YOUR_CALM,
    FLAG_ACK,
    H2_PREFACE,
    TYPE_GOAWAY,
    TYPE_SETTINGS,
    connect_socket,
    make_frame,
    read_frame,
)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="TLS port to connect to")
    parser.add_argument("--count", type=int, required=True, help="SETTINGS frames after the connection preface's")
    parser.add_argument("--expect", choices=("acks", "calm"), required=True)
    parser.add_argument("--timeout", type=float, default=10.0, help="seconds to wait for the expected answer")
    args = parser.parse_args()

    # Empty frames carry no parameters, so max_settings_per_minute stays out of play.
    burst = make_frame(TYPE_SETTINGS, 0, 0) * (1 + args.count)
    deadline = time.monotonic() + args.timeout
    settings_acks = 0
    tls_socket = connect_socket(args.port)
    try:
        tls_socket.sendall(H2_PREFACE + burst)
        while True:
            tls_socket.settimeout(max(0.01, deadline - time.monotonic()))
            frame = read_frame(tls_socket)
            if frame is None:
                print(f"EOF after settings_acks={settings_acks}")
                return 1
            if frame["type"] == TYPE_SETTINGS and frame["flags"] & FLAG_ACK:
                settings_acks += 1
                # ATS processes frames in order, so the last ACK shows it accepted the whole burst.
                if args.expect == "acks" and settings_acks == 1 + args.count:
                    print(f"settings_acks={settings_acks}")
                    return 0
            elif frame["type"] == TYPE_SETTINGS:
                tls_socket.sendall(make_frame(TYPE_SETTINGS, FLAG_ACK, 0))
            elif frame["type"] == TYPE_GOAWAY:
                error_code = int.from_bytes(frame["payload"][4:8], "big")
                print(f"goaway={error_code} settings_acks={settings_acks}")
                return 0 if args.expect == "calm" and error_code == ENHANCE_YOUR_CALM else 1
    except (OSError, RuntimeError) as error:
        print(f"{error!r} after settings_acks={settings_acks}")
        return 1
    finally:
        tls_socket.close()


if __name__ == "__main__":
    sys.exit(main())
