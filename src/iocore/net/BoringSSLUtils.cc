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

// Borrowed from Envoy
// https://github.com/envoyproxy/envoy/blob/329b2491949fc52f4dc5c4a778ea158bfe6fe979/source/extensions/transport_sockets/tls/context_impl.cc#L962

#include "BoringSSLUtils.h"

#ifdef OPENSSL_IS_BORINGSSL
#include <openssl/bytestring.h>
#include <openssl/digest.h>
#include <openssl/evp.h>
#include <openssl/nid.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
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

  // Whether the RSA key is large enough for the scheme, one of the RSA schemes that TLS 1.2 or 1.3 allows. The library
  // skips an RSA-PSS scheme unless the key's size in bytes is at least twice the hash's plus two, the room for the hash and
  // a salt as long as it; a 1024-bit key is too small for SHA-512. It checks no size for PKCS#1 schemes.
  bool
  can_sign(const EVP_PKEY *rsa_key, uint16_t scheme)
  {
    if (!SSL_is_signature_algorithm_rsa_pss(scheme)) {
      return true;
    }
    return static_cast<size_t>(EVP_PKEY_size(rsa_key)) >= 2 * EVP_MD_size(SSL_get_signature_algorithm_digest(scheme)) + 2;
  }

  // Whether the signature_algorithms list, which holds a whole number of schemes, holds one of the schemes that the RSA
  // key, if there is one, can sign with.
  bool
  lists_any(CBS signature_algorithms, std::span<const uint16_t> schemes, const EVP_PKEY *rsa_key)
  {
    uint16_t scheme;

    while (CBS_get_u16(&signature_algorithms, &scheme)) {
      if (std::find(schemes.begin(), schemes.end(), scheme) != schemes.end() && (rsa_key == nullptr || can_sign(rsa_key, scheme))) {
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

  struct ProtocolVersion {
    uint16_t version;
    uint32_t disabled_by; ///< The SSL_OP_NO_* option that disables the version.
  };

  // The protocol versions, from the lowest.
  constexpr ProtocolVersion PROTOCOL_VERSIONS[] = {
    {TLS1_VERSION,   SSL_OP_NO_TLSv1  },
    {TLS1_1_VERSION, SSL_OP_NO_TLSv1_1},
    {TLS1_2_VERSION, SSL_OP_NO_TLSv1_2},
    {TLS1_3_VERSION, SSL_OP_NO_TLSv1_3},
  };

  // The version the library will negotiate with the client, the way it does once the certificate is chosen: the highest
  // version that the server enables and the client offers. Returns 0 where the handshake fails instead: they have no
  // version in common, or the client's supported_versions can't be parsed. QUIC's requirement of TLS 1.3 needs no step of
  // its own: a QUIC client offers only TLS 1.3 (RFC 9001 section 4.2), and the range here holds it wherever the library's
  // does, as quiche makes TLS 1.3 the minimum and the sni.yaml settings that lower it also clear the SSL_OP_NO_* options.
  uint16_t
  negotiated_version(const SSL_CLIENT_HELLO *ssl_client_hello)
  {
    const SSL *ssl         = ssl_client_hello->ssl;
    uint16_t   min_version = SSL_get_min_proto_version(ssl);
    uint16_t   max_version = SSL_get_max_proto_version(ssl);
    uint32_t   options     = SSL_get_options(ssl);
    bool       any_enabled = false;

    // The SSL_OP_NO_* options narrow the range to its lowest run of enabled versions.
    for (size_t i = 0; i < std::size(PROTOCOL_VERSIONS); ++i) {
      auto const [version, disabled_by] = PROTOCOL_VERSIONS[i];

      if (version < min_version) {
        continue;
      }
      if (version > max_version) {
        break;
      }
      if (!(options & disabled_by)) {
        if (!any_enabled) {
          any_enabled = true;
          min_version = version;
        }
      } else if (any_enabled) {
        max_version = PROTOCOL_VERSIONS[i - 1].version;
        break;
      }
    }
    if (!any_enabled) {
      return 0;
    }

    const uint8_t *data;
    size_t         len;
    CBS            versions{};
    bool const     listed = SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_supported_versions, &data, &len);

    if (listed) {
      CBS extension;

      CBS_init(&extension, data, len);
      if (!CBS_get_u8_length_prefixed(&extension, &versions) || CBS_len(&extension) != 0) {
        return 0;
      }
    }

    for (auto it = std::rbegin(PROTOCOL_VERSIONS); it != std::rend(PROTOCOL_VERSIONS); ++it) {
      uint16_t const version = it->version;

      if (version < min_version || version > max_version) {
        continue;
      }
      // Without supported_versions, the client offers every version up to the one its ClientHello names, and at most TLS
      // 1.2.
      if (!listed) {
        if (version <= std::min<uint16_t>(ssl_client_hello->version, TLS1_2_VERSION)) {
          return version;
        }
        continue;
      }

      CBS rest = versions;

      // The library looks for each version in turn, and fails the handshake if it reaches a stray byte at the end of the
      // list first.
      while (CBS_len(&rest) > 0) {
        uint16_t offer;

        if (!CBS_get_u16(&rest, &offer)) {
          return 0;
        }
        if (offer == version) {
          return version;
        }
      }
    }
    return 0;
  }
} // namespace

bool
isRsaKeyTooSmallForSomeScheme(const EVP_PKEY *rsa_key)
{
  return std::ranges::any_of(TLS12_RSA_SCHEMES, [rsa_key](uint16_t scheme) { return !can_sign(rsa_key, scheme); });
}

bool
isClientRsaCapable(const SSL_CLIENT_HELLO *ssl_client_hello, const EVP_PKEY *rsa_key)
{
  uint16_t const version = negotiated_version(ssl_client_hello);

  // Where no version can be negotiated, the handshake fails whatever certificate is chosen.
  if (version == 0) {
    return true;
  }

  const uint8_t *data;
  size_t         len;
  bool           listed = false;
  CBS            signature_algorithms{};

  if (SSL_early_callback_ctx_extension_get(ssl_client_hello, TLSEXT_TYPE_signature_algorithms, &data, &len)) {
    CBS extension;

    CBS_init(&extension, data, len);
    // The library fails the handshake on a list it can't parse; answering yes leaves the classification to
    // isClientEcdsaCapable. Before TLS 1.2, it checks only the list's length.
    if (!CBS_get_u16_length_prefixed(&extension, &signature_algorithms) || CBS_len(&extension) != 0) {
      return true;
    }
    if (version >= TLS1_2_VERSION && (CBS_len(&signature_algorithms) == 0 || CBS_len(&signature_algorithms) % 2 != 0)) {
      return true;
    }
    listed = true;
  }

  // Over TLS 1.3, the cipher suite doesn't name the key, and the server signs its handshake with an RSA key only by
  // RSA-PSS. Answering yes for a client without signature_algorithms leaves the classification to isClientEcdsaCapable.
  if (version >= TLS1_3_VERSION) {
    return !listed || lists_any(signature_algorithms, TLS13_RSA_SCHEMES, rsa_key);
  }

  // Before TLS 1.3, an RSA key needs a cipher suite with RSA authentication: one with RSA key exchange, where the server
  // signs nothing, or one whose key exchange the server signs. Over TLS 1.2 the signature needs an RSA scheme the client
  // accepts; a client that sends no signature_algorithms accepts RSA with SHA-1 (RFC 5246 section 7.4.1.4.1). Before TLS
  // 1.2, the scheme is fixed, whatever the client lists.
  bool const signature_ok = version < TLS1_2_VERSION || !listed || lists_any(signature_algorithms, TLS12_RSA_SCHEMES, rsa_key);
  CBS        cipher_suites;

  CBS_init(&cipher_suites, ssl_client_hello->cipher_suites, ssl_client_hello->cipher_suites_len);
  while (CBS_len(&cipher_suites) > 0) {
    uint16_t cipher_id;

    if (!CBS_get_u16(&cipher_suites, &cipher_id)) {
      return true;
    }

    const SSL_CIPHER *cipher = SSL_get_cipher_by_value(cipher_id);

    if (cipher == nullptr || SSL_CIPHER_get_min_version(cipher) > version || SSL_CIPHER_get_auth_nid(cipher) != NID_auth_rsa ||
        !is_enabled(ssl_client_hello->ssl, cipher)) {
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
