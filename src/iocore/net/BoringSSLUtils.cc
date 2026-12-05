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

// Borrowed from Envoy
// https://github.com/envoyproxy/envoy/blob/329b2491949fc52f4dc5c4a778ea158bfe6fe979/source/extensions/transport_sockets/tls/context_impl.cc#L962

#include "BoringSSLUtils.h"

#ifdef OPENSSL_IS_BORINGSSL
#include <openssl/bytestring.h>
#include <openssl/nid.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace BoringSSLUtils
{
bool
cbsContainsU16(CBS &cbs, uint16_t n)
{
  while (CBS_len(&cbs) > 0) {
    uint16_t v;
    if (!CBS_get_u16(&cbs, &v)) {
      return false;
    }
    if (v == n) {
      return true;
    }
  }

  return false;
}

bool
isCipherEnabled(SSL_CTX *ctx, uint16_t cipher_id, uint16_t client_version)
{
  const SSL_CIPHER *c = SSL_get_cipher_by_value(cipher_id);
  if (c == nullptr) {
    return false;
  }
  // Skip TLS 1.2 only ciphersuites unless the client supports it.
  if (SSL_CIPHER_get_min_version(c) > client_version) {
    return false;
  }
  if (SSL_CIPHER_get_auth_nid(c) != NID_auth_ecdsa) {
    return false;
  }
  for (const SSL_CIPHER *our_c : SSL_CTX_get_ciphers(ctx)) {
    if (SSL_CIPHER_get_id(our_c) == SSL_CIPHER_get_id(c)) {
      return true;
    }
  }
  return false;
}

bool
isClientEcdsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello)
{
  CBS client_hello;
  CBS_init(&client_hello, ssl_client_hello->client_hello, ssl_client_hello->client_hello_len);

  // This is the TLSv1.3 case (TLSv1.2 on the wire and the supported_versions extensions present).
  // We just need to look at signature algorithms.
  const uint16_t client_version = ssl_client_hello->version;
  if (client_version == TLS1_2_VERSION && true) {
    // If the supported_versions extension is found then we assume that the client is competent
    // enough that just checking the signature_algorithms is sufficient.
    const uint8_t *supported_versions_data;
    size_t         supported_versions_len;
    if (SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_supported_versions, &supported_versions_data,
                                             &supported_versions_len)) {
      const uint8_t *signature_algorithms_data;
      size_t         signature_algorithms_len;
      if (SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_signature_algorithms, &signature_algorithms_data,
                                               &signature_algorithms_len)) {
        CBS signature_algorithms_ext, signature_algorithms;
        CBS_init(&signature_algorithms_ext, signature_algorithms_data, signature_algorithms_len);
        if (!CBS_get_u16_length_prefixed(&signature_algorithms_ext, &signature_algorithms) ||
            CBS_len(&signature_algorithms_ext) != 0) {
          return false;
        }
        if (cbsContainsU16(signature_algorithms, SSL_SIGN_ECDSA_SECP256R1_SHA256)) {
          return true;
        }
      }

      return false;
    }
  }

  // Otherwise we are < TLSv1.3 and need to look at both the curves in the supported_groups for
  // ECDSA and also for a compatible cipher suite. https://tools.ietf.org/html/rfc4492#section-5.1.1
  const uint8_t *curvelist_data;
  size_t         curvelist_len;
  if (!SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_supported_groups, &curvelist_data, &curvelist_len)) {
    return false;
  }

  CBS curvelist;
  CBS_init(&curvelist, curvelist_data, curvelist_len);

  // We only support P256 ECDSA curves today.
  if (!cbsContainsU16(curvelist, SSL_CURVE_SECP256R1)) {
    return false;
  }

  // The client must have offered an ECDSA ciphersuite that we like.
  CBS cipher_suites;
  CBS_init(&cipher_suites, ssl_client_hello->cipher_suites, ssl_client_hello->cipher_suites_len);

  while (CBS_len(&cipher_suites) > 0) {
    uint16_t cipher_id;
    if (!CBS_get_u16(&cipher_suites, &cipher_id)) {
      return false;
    }

    SSL_CTX *ctx = SSL_get_SSL_CTX(ssl_client_hello->ssl);
    if (isCipherEnabled(ctx, cipher_id, client_version)) {
      return true;
    }
  }
  return false;
}

namespace
{
  // RSA signature schemes that a TLS 1.3 server can sign its handshake with using an rsaEncryption key (RFC 8446 section
  // 4.2.3).
  constexpr std::array<uint16_t, 3> TLS13_RSA_SCHEMES{SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA384,
                                                      SSL_SIGN_RSA_PSS_RSAE_SHA512};

  // RSA signature schemes that a TLS 1.2 server can sign its key exchange with.
  constexpr std::array<uint16_t, 7> TLS12_RSA_SCHEMES{
    SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PKCS1_SHA256,
    SSL_SIGN_RSA_PKCS1_SHA384,    SSL_SIGN_RSA_PKCS1_SHA512,    SSL_SIGN_RSA_PKCS1_SHA1,
  };

  // Whether the signature_algorithms list, which holds a whole number of schemes, holds one of the schemes.
  bool
  lists_any(CBS signature_algorithms, std::span<const uint16_t> schemes)
  {
    uint16_t scheme;

    while (CBS_get_u16(&signature_algorithms, &scheme)) {
      if (std::find(schemes.begin(), schemes.end(), scheme) != schemes.end()) {
        return true;
      }
    }
    return false;
  }

  // Whether the connection enables the cipher suite. A list that sni.yaml sets on the connection before the certificate is
  // chosen takes the place of the context's.
  bool
  is_enabled(const SSL *ssl, const SSL_CIPHER *cipher)
  {
    for (const SSL_CIPHER *ours : SSL_get_ciphers(ssl)) {
      if (SSL_CIPHER_get_id(ours) == SSL_CIPHER_get_id(cipher)) {
        return true;
      }
    }
    return false;
  }

  // Whether the connection will negotiate TLS 1.3 with the client: the client offers it, and the server allows it. With a
  // supported_versions extension, the library ignores the ClientHello's legacy version (RFC 8446 section 4.2.1).
  bool
  negotiates_tls13(const SSL_CLIENT_HELLO *ssl_client_hello)
  {
    const uint8_t *data;
    size_t         len;
    CBS            extension, versions;
    uint16_t       version;
    bool           offered = false;

    if (!SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_supported_versions, &data, &len)) {
      return false;
    }
    CBS_init(&extension, data, len);
    if (!CBS_get_u8_length_prefixed(&extension, &versions)) {
      return false;
    }
    while (!offered && CBS_get_u16(&versions, &version)) {
      offered = version == TLS1_3_VERSION;
    }

    const SSL *ssl = ssl_client_hello->ssl;

    return offered && SSL_get_max_proto_version(ssl) >= TLS1_3_VERSION && !(SSL_get_options(ssl) & SSL_OP_NO_TLSv1_3);
  }
} // namespace

bool
isClientRsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello)
{
  const uint8_t *data;
  size_t         len;
  bool           listed = false;
  CBS            signature_algorithms{};

  if (SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_signature_algorithms, &data, &len)) {
    CBS extension;

    CBS_init(&extension, data, len);
    // Answering yes for a list that can't be parsed leaves the classification to isClientEcdsaCapable.
    if (!CBS_get_u16_length_prefixed(&extension, &signature_algorithms) || CBS_len(&extension) != 0 ||
        CBS_len(&signature_algorithms) % 2 != 0) {
      return true;
    }
    listed = true;
  }

  // Over TLS 1.3, the cipher suite doesn't name the key, and the server signs its handshake with an RSA key only by
  // RSA-PSS. Answering yes for a client without signature_algorithms leaves the classification to isClientEcdsaCapable.
  if (negotiates_tls13(ssl_client_hello)) {
    return !listed || lists_any(signature_algorithms, TLS13_RSA_SCHEMES);
  }

  // Before TLS 1.3, an RSA key needs a cipher suite with RSA authentication: one with RSA key exchange, where the server
  // signs nothing, or one whose key exchange the server signs with an RSA scheme the client accepts. A client that sends
  // no signature_algorithms accepts RSA with SHA-1 for RSA suites (RFC 5246 section 7.4.1.4.1).
  bool const signature_ok = !listed || lists_any(signature_algorithms, TLS12_RSA_SCHEMES);
  CBS        cipher_suites;

  CBS_init(&cipher_suites, ssl_client_hello->cipher_suites, ssl_client_hello->cipher_suites_len);
  while (CBS_len(&cipher_suites) > 0) {
    uint16_t cipher_id;

    if (!CBS_get_u16(&cipher_suites, &cipher_id)) {
      return true;
    }

    const SSL_CIPHER *cipher = SSL_get_cipher_by_value(cipher_id);

    if (cipher == nullptr || SSL_CIPHER_get_min_version(cipher) > ssl_client_hello->version ||
        SSL_CIPHER_get_auth_nid(cipher) != NID_auth_rsa || !is_enabled(ssl_client_hello->ssl, cipher)) {
      continue;
    }
    if (SSL_CIPHER_get_kx_nid(cipher) == NID_kx_rsa || signature_ok) {
      return true;
    }
  }
  return false;
}

} // namespace BoringSSLUtils
#endif
