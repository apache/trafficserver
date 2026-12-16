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
"""Generate certificate secrets and verify live secret rotation over TLS."""

import argparse
import hashlib
import os
from pathlib import Path
import socket
import ssl
import subprocess
import time


def prepare(ssl_dir: Path, key_type: str, default_has_name: bool) -> None:
    ssl_dir.mkdir(parents=True, exist_ok=True)
    for name in ('default', 'named'):
        key = ssl_dir / f'{name}.key'
        key_args = ['ec', '-pkeyopt', 'ec_paramgen_curve:P-256'] if key_type == 'EC' else ['rsa:2048']
        subject = f'/CN={name}.test' if name != 'default' or default_has_name else '/O=ATS test'
        for serial, suffix in ((1, 'initial'), (2, 'updated')):
            cert = ssl_dir / f'{name}-{suffix}.pem'
            command = ['openssl', 'req', '-x509', '-nodes', '-days', '2', '-subj', subject, '-set_serial', str(serial)]
            if suffix == 'initial':
                command += ['-newkey', *key_args, '-keyout', str(key)]
            else:
                command += ['-key', str(key)]
            subprocess.run([*command, '-out', str(cert)], check=True, capture_output=True)
            cert.write_bytes(cert.read_bytes() + key.read_bytes())
        active = ssl_dir / f'{name}.pem'
        active.write_bytes((ssl_dir / f'{name}-initial.pem').read_bytes())
        # The plugin compares mtimes at whole-second resolution.
        old_time = time.time() - 10
        os.utime(active, (old_time, old_time))


def expected_certificate(path: Path) -> bytes:
    pem = path.read_text()
    end = pem.index('-----END CERTIFICATE-----') + len('-----END CERTIFICATE-----')
    return ssl.PEM_cert_to_DER_cert(pem[:end])


def peer_certificate(port: int, server_name: str | None, version: ssl.TLSVersion) -> bytes:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = version
    context.maximum_version = version
    with socket.create_connection(('127.0.0.1', port), timeout=3) as sock:
        with context.wrap_socket(sock, server_hostname=server_name) as tls:
            return tls.getpeercert(binary_form=True)


def verify(port: int, expected: dict[str, bytes]) -> None:
    for version in (ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3):
        for server_name, name in ((None, 'default'), ('default.test', 'default'), ('named.test', 'named')):
            actual = peer_certificate(port, server_name, version)
            if actual != expected[name]:
                raise AssertionError(
                    f'{version.name}, SNI={server_name}: expected {hashlib.sha256(expected[name]).hexdigest()}, '
                    f'got {hashlib.sha256(actual).hexdigest()}'
                )


def rotate(ssl_dir: Path, port: int, default_first: bool) -> None:
    expected = {name: expected_certificate(ssl_dir / f'{name}-initial.pem') for name in ('default', 'named')}
    verify(port, expected)
    print('Verified initial default and named certificates', flush=True)
    for name in ('default', 'named') if default_first else ('named', 'default'):
        replacement = ssl_dir / f'{name}.next'
        replacement.write_bytes((ssl_dir / f'{name}-updated.pem').read_bytes())
        replacement.replace(ssl_dir / f'{name}.pem')
        expected[name] = expected_certificate(ssl_dir / f'{name}-updated.pem')
        deadline = time.monotonic() + 15
        while True:
            try:
                verify(port, expected)
                break
            except (AssertionError, OSError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.1)
        print(f'Verified updated {name} certificate over TLS 1.2 and TLS 1.3', flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    prepare_parser = commands.add_parser('prepare')
    prepare_parser.add_argument('ssl_dir', type=Path)
    prepare_parser.add_argument('--key-type', choices=('EC', 'RSA'), required=True)
    prepare_parser.add_argument('--no-default-name', action='store_true')
    rotate_parser = commands.add_parser('rotate')
    rotate_parser.add_argument('ssl_dir', type=Path)
    rotate_parser.add_argument('--port', type=int, required=True)
    rotate_parser.add_argument('--default-first', action='store_true')
    args = parser.parse_args()
    if args.command == 'prepare':
        prepare(args.ssl_dir, args.key_type, not args.no_default_name)
    else:
        rotate(args.ssl_dir, args.port, args.default_first)


if __name__ == '__main__':
    main()
