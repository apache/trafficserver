/** @file

  @par License

  Licensed to the Apache Software Foundation (ASF) under one
  or more contributor license agreements.  See the NOTICE file
  distributed with this work for additional information
  regarding copyright ownership.  The ASF licenses this file
  to you under the Apache License, Version 2.0 (the
  "License"); you may not use this file except in compliance
  with the License.  You may obtain a copy of the License at

      http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.
 */

#include <openssl/ssl.h>

#ifdef OPENSSL_IS_BORINGSSL
namespace BoringSSLUtils
{
bool isClientEcdsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello);

/** Whether the server may be able to complete a handshake with the client using a certificate with an RSA key.

    The rules depend on the version the library will negotiate with the client. Over TLS 1.3, the client must accept an
    RSA-PSS signature. Before TLS 1.3, it must offer a cipher suite for that version with RSA authentication that the
    connection enables; over TLS 1.2, the suite must also have RSA key exchange, or the client must accept an RSA
    signature. This tells an ECDSA client whose curve isn't recognized, such as one that supports only P-384, apart from a
    client that can use RSA. It doesn't check everything the library does, such as a shared ECDHE group; where it can't
    tell, such as with a ClientHello it can't parse, it answers yes, which leaves the classification to
    isClientEcdsaCapable.
 */
bool isClientRsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello);

} // namespace BoringSSLUtils
#endif
