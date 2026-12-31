#!/usr/bin/env python3
'''
Download objects from ATS over TLS and inspect the TLS records on the wire:
confirm each body arrives intact AND that application-data records follow the
configured default, fixed or dynamic record-size strategy.

A MemoryBIO drives the handshake so the raw ciphertext stream is visible; the
5-byte TLS record headers (type, version, length) are in cleartext, so record
sizes can be measured without decrypting. TLS 1.2 is pinned so that handshake
messages are their own record type (22) and only real application data is type 23,
and the cipher is restricted to AEAD (GCM) suites so each record's ciphertext is
its plaintext plus a fixed overhead, letting record sizes be checked exactly.

With --second-request-after, a second request follows on the same connection
after the given idle time, so the dynamic strategy's idle reset can be observed.
'''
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
import sys
import time
from collections.abc import Iterator

TLS_APPLICATION_DATA = 23
# TLS 1.2 GCM ciphertext is the plaintext plus an 8-byte explicit nonce and a 16-byte tag.
TLS12_GCM_OVERHEAD = 24
# The largest plaintext a TLS record may carry, 2^14 (RFC 5246 section 6.2.1, RFC 8446 section 5.1).
# The default strategy leaves record sizing to the TLS library, which fills records to this size.
TLS_MAX_PLAINTEXT_RECORD = 16384
# These mirror the dynamic record sizing constants in src/iocore/net/P_SSLNetVConnection.h.
DYNAMIC_SMALL_RECORD = 1300  # SSL_DEF_TLS_RECORD_SIZE
DYNAMIC_MAX_RECORD = TLS_MAX_PLAINTEXT_RECORD  # SSL_MAX_TLS_RECORD_SIZE
DYNAMIC_BYTE_THRESHOLD = 1_000_000  # SSL_DEF_TLS_RECORD_BYTE_THRESHOLD
DYNAMIC_IDLE_RESET_SECONDS = 1.0  # SSL_DEF_TLS_RECORD_MSEC_THRESHOLD


def iter_record_lengths(buf: bytes | bytearray) -> Iterator[tuple[int, int]]:
    '''Yield (content_type, record_length) for each complete TLS record in buf.

    :param buf: Raw TLS stream starting at a record boundary; a truncated trailing record is ignored.
    '''
    i, n = 0, len(buf)
    while i + 5 <= n:
        content_type = buf[i]
        length = (buf[i + 3] << 8) | buf[i + 4]
        if i + 5 + length > n:
            break  # truncated trailing record
        yield content_type, length
        i += 5 + length


def verify_largest_record(app_lengths: list[int], plaintext_limit: int, label: str) -> bool:
    '''Verify the largest record carries exactly plaintext_limit bytes.

    Smaller records are expected at write boundaries; a larger one means the limit was
    exceeded, and no record reaching it means the writes were split below it.

    :param app_lengths: Ciphertext lengths of the response's application-data records, in bytes.
    :param plaintext_limit: The plaintext bytes a full record should carry.
    :param label: Names the response and strategy in failure messages.
    '''
    expected = plaintext_limit + TLS12_GCM_OVERHEAD
    largest = max(app_lengths)
    if largest > expected:
        print(f'FAIL: {label}: a record ({largest}) exceeds {plaintext_limit} bytes of plaintext ({expected} on the wire)')
        return False
    if largest < expected:
        print(f'FAIL: {label}: no record reaches {plaintext_limit} bytes of plaintext ({expected} on the wire); largest {largest}')
        return False
    return True


def plaintext_before_large_records(app_lengths: list[int]) -> int | None:
    '''Return the plaintext bytes sent before the first record larger than the dynamic small size.

    :param app_lengths: Ciphertext lengths of the response's application-data records, in bytes.
    :returns: None when no record is larger than the dynamic small size.
    '''
    small_limit = DYNAMIC_SMALL_RECORD + TLS12_GCM_OVERHEAD
    first_large = next((i for i, length in enumerate(app_lengths) if length > small_limit), None)
    if first_large is None:
        return None
    return sum(length - TLS12_GCM_OVERHEAD for length in app_lengths[:first_large])


def verify_dynamic_records(app_lengths: list[int], *, expect_ramp: bool, label: str) -> bool:
    '''Verify dynamic sizing sends small records until the byte threshold, then full ones.

    :param app_lengths: Ciphertext lengths of the response's application-data records, in bytes.
    :param expect_ramp: Whether the response should start with small records, as on a new
        or idle connection, rather than continue with large ones.
    :param label: Names the response in failure messages.
    '''
    before_large = plaintext_before_large_records(app_lengths)
    if before_large is None:
        print(f'FAIL: {label}: dynamic sizing never sent a large TLS record')
        return False
    if expect_ramp and before_large < DYNAMIC_BYTE_THRESHOLD:
        print(
            f'FAIL: {label}: large records began after {before_large} plaintext bytes; expected at least {DYNAMIC_BYTE_THRESHOLD}'
        )
        return False
    if not expect_ramp and before_large >= DYNAMIC_BYTE_THRESHOLD:
        print(f'FAIL: {label}: small records resumed for {before_large} plaintext bytes without an idle period')
        return False
    return verify_largest_record(app_lengths, DYNAMIC_MAX_RECORD, f'{label} dynamic')


class TlsRecordClient:
    '''A TLS 1.2 client that keeps every ciphertext byte the server sends.'''

    def __init__(self, port: int, host: str) -> None:
        '''Connect to ATS and complete the TLS handshake.

        :param port: ATS TLS port.
        :param host: SNI name.
        '''
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        # SECLEVEL=0 keeps the small test cert usable.
        ctx.set_ciphers(
            'ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:'
            'ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:'
            'AES128-GCM-SHA256:AES256-GCM-SHA384@SECLEVEL=0'
        )
        self._incoming, self._outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        self._tls = ctx.wrap_bio(self._incoming, self._outgoing, server_hostname=host)
        self._sock = socket.create_connection(('127.0.0.1', port), timeout=30)
        self._sock.settimeout(30)
        self.raw = bytearray()
        self._plaintext = bytearray()

        while True:
            try:
                self._tls.do_handshake()
                break
            except ssl.SSLWantReadError:
                self._flush()
                if not self._feed():
                    raise ConnectionError('server closed during handshake')
        self._flush()

    def _flush(self) -> None:
        data = self._outgoing.read()
        if data:
            self._sock.sendall(data)

    def _feed(self) -> bool:
        chunk = self._sock.recv(65536)
        if chunk:
            self.raw.extend(chunk)
            self._incoming.write(chunk)
        return bool(chunk)

    def _read_plaintext(self) -> bool:
        '''Append newly decrypted bytes to the plaintext buffer; return False once the server is done.'''
        try:
            data = self._tls.read(65536)
            if not data:
                return False  # clean close_notify
            self._plaintext.extend(data)
            return True
        except ssl.SSLWantReadError:
            self._flush()
            return self._feed()
        except ssl.SSLEOFError:
            return False

    def get(self, host: str, path: str, *, keep_alive: bool) -> tuple[int, int]:
        '''Send one request and read its whole response.

        :param host: Host header value.
        :param path: Request path.
        :param keep_alive: Whether to keep the connection open for another request.
        :returns: The response body length in bytes (-1 if the headers never completed) and the
            offset into raw at which the response's records end.
        '''
        connection = 'keep-alive' if keep_alive else 'close'
        self._tls.write(f'GET {path} HTTP/1.1\r\nHost: {host}\r\nConnection: {connection}\r\n\r\n'.encode())
        self._flush()

        while (separator := self._plaintext.find(b'\r\n\r\n')) < 0:
            if not self._read_plaintext():
                return -1, len(self.raw)
        headers = self._plaintext[:separator].decode(errors='replace').split('\r\n')[1:]
        fields = {name.strip().lower(): value.strip() for name, _, value in (line.partition(':') for line in headers)}
        content_length = int(fields.get('content-length', '-1'))
        body_start = separator + 4

        while content_length < 0 or len(self._plaintext) - body_start < content_length:
            if not self._read_plaintext():
                break
        body_length = len(self._plaintext) - body_start
        del self._plaintext[:]
        return body_length, len(self.raw)


def main() -> int:
    parser = argparse.ArgumentParser(description='Measure ATS TLS record sizes on a download.')
    parser.add_argument('-p', '--port', type=int, required=True, help='ATS TLS port')
    parser.add_argument('--host', default='ex.test', help='Host header / SNI')
    parser.add_argument('--path', default='/obj', help='request path')
    sizing = parser.add_mutually_exclusive_group(required=True)
    sizing.add_argument('--max-record', type=int, help='positive proxy.config.ssl.max_record_size clamp')
    sizing.add_argument('--dynamic', action='store_true', help='expect dynamic TLS record sizing')
    sizing.add_argument('--default', action='store_true', help='expect the default, unclamped record sizing')
    parser.add_argument('--expect-bytes', type=int, required=True, help='expected response body length')
    parser.add_argument(
        '--second-request-after', type=float, help='send a second request on the connection after this many idle seconds'
    )
    args = parser.parse_args()

    requests = 1 if args.second_request_after is None else 2
    try:
        client = TlsRecordClient(args.port, args.host)
    except ConnectionError as error:
        print(f'FAIL: {error}')
        return 2

    ok = True
    start = 0
    for index in range(requests):
        if index > 0:
            time.sleep(args.second_request_after)
        body_length, end = client.get(args.host, args.path, keep_alive=index + 1 < requests)
        app_lengths = [
            length for content_type, length in iter_record_lengths(client.raw[start:end]) if content_type == TLS_APPLICATION_DATA
        ]
        start = end
        label = f'response {index + 1}'
        largest = max(app_lengths) if app_lengths else 0
        print(
            f'{label}: app_data_records={len(app_lengths)} max_record_len={largest} body_len={body_length} expect={args.expect_bytes}'
        )

        if body_length != args.expect_bytes:
            print(f'FAIL: {label}: body length {body_length} != expected {args.expect_bytes}')
            return 1
        if len(app_lengths) < 2:
            print(f'FAIL: {label}: too few application-data records to judge record sizing')
            return 1

        if args.dynamic:
            expect_ramp = index == 0 or args.second_request_after > DYNAMIC_IDLE_RESET_SECONDS
            ok = verify_dynamic_records(app_lengths, expect_ramp=expect_ramp, label=label) and ok
        elif args.default:
            ok = verify_largest_record(app_lengths, TLS_MAX_PLAINTEXT_RECORD, f'{label} default') and ok
        else:
            assert args.max_record is not None
            ok = verify_largest_record(app_lengths, args.max_record, f'{label} clamp') and ok

    if not ok:
        return 1
    print('PASS: application-data records follow the configured sizing strategy')
    return 0


if __name__ == '__main__':
    sys.exit(main())
