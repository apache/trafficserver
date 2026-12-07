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

# Generates signed-ip.pem, an origin certificate whose only identity is an
# iPAddress subjectAltName for 127.0.0.1. Its common name is not an address, so
# only an IP-ID match against the SAN can accept it. Requires OpenSSL 3 (not
# LibreSSL) and must run in this directory, next to signer.pem and signer.key.

set -e
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

openssl req -newkey rsa:2048 -nodes \
  -keyout "$tmp/key.pem" -out "$tmp/req.csr" \
  -subj "/C=US/ST=IL/O=Yahoo/OU=Edge/CN=ip-san-only"
printf 'subjectAltName=IP:127.0.0.1\nbasicConstraints=CA:FALSE\n' > "$tmp/ext.cnf"
# Ends before signer.pem expires.
openssl x509 -req -in "$tmp/req.csr" -CA signer.pem -CAkey signer.key \
  -CAcreateserial -CAserial "$tmp/serial" -days 1520 -sha256 \
  -extfile "$tmp/ext.cnf" -out "$tmp/cert.pem"
cat "$tmp/cert.pem" "$tmp/key.pem" > signed-ip.pem
