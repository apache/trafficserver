/** @file

  @section license License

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
    client that can use RSA. With the key of a chosen RSA certificate, an RSA-PSS scheme counts only if the key is large
    enough for it. It doesn't check everything the library does, such as a shared ECDHE group; where it can't
    tell, such as with a ClientHello it can't parse, it answers yes, which leaves the classification to
    isClientEcdsaCapable.

    @param[in] ssl_client_hello The client's ClientHello.
    @param[in] rsa_key The key of the RSA certificate chosen for the client, whose size limits the RSA-PSS signatures it can
        make; nullptr to answer for RSA keys in general.
    @return @c true if the server may be able to complete the handshake, @c false if it can't.
 */
bool isClientRsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello, const EVP_PKEY *rsa_key = nullptr);

/** Whether the RSA key is too small for some RSA signature scheme the library may sign with. Only for such a key can
    isClientRsaCapable answer differently with the key than without it.

    @param[in] rsa_key The RSA key.
    @return @c true if the key is too small for some scheme, @c false if it is large enough for all of them.
 */
bool isRsaKeyTooSmallForSomeScheme(const EVP_PKEY *rsa_key);

} // namespace BoringSSLUtils
#endif
