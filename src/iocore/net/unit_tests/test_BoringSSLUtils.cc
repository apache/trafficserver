/** @file

  Unit tests for BoringSSLUtils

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

#include "../BoringSSLUtils.h"

#include <catch2/catch_test_macros.hpp>

#ifdef OPENSSL_IS_BORINGSSL
#include <openssl/ssl.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>

namespace
{
// Cipher suite values (RFC 5288, RFC 5289, RFC 4492, RFC 8446).
constexpr uint16_t ECDHE_ECDSA_AES128_GCM = 0xc02b;
constexpr uint16_t ECDHE_RSA_AES128_GCM   = 0xc02f;
constexpr uint16_t ECDHE_RSA_AES128_SHA   = 0xc013;
constexpr uint16_t RSA_AES128_GCM         = 0x009c;
constexpr uint16_t TLS13_AES_128_GCM      = 0x1301;
// A GREASE value (RFC 8701), which names no cipher suite.
constexpr uint16_t GREASE = 0x0a0a;

// Lists of suites the server enables, with and without RSA key exchange.
constexpr char WITH_RSA_KEY_EXCHANGE[]    = "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:AES128-GCM-SHA256";
constexpr char WITHOUT_RSA_KEY_EXCHANGE[] = "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256";

struct SslCtxDeleter {
  void
  operator()(SSL_CTX *ctx) const
  {
    SSL_CTX_free(ctx);
  }
};

struct SslDeleter {
  void
  operator()(SSL *ssl) const
  {
    SSL_free(ssl);
  }
};

// Appends a 16-bit big-endian value.
void
put_u16(std::vector<uint8_t> &out, uint16_t value)
{
  out.push_back(static_cast<uint8_t>(value >> 8));
  out.push_back(static_cast<uint8_t>(value & 0xff));
}

// Appends an extension with the given body.
void
put_extension(std::vector<uint8_t> &extensions, uint16_t type, std::vector<uint8_t> const &body)
{
  put_u16(extensions, type);
  put_u16(extensions, static_cast<uint16_t>(body.size()));
  extensions.insert(extensions.end(), body.begin(), body.end());
}

// Returns the body of a signature_algorithms extension listing the schemes.
std::vector<uint8_t>
signature_algorithms(std::initializer_list<uint16_t> schemes)
{
  std::vector<uint8_t> body;

  put_u16(body, static_cast<uint16_t>(2 * schemes.size()));
  for (uint16_t scheme : schemes) {
    put_u16(body, scheme);
  }
  return body;
}

// The parts of a ClientHello that isClientRsaCapable reads.
struct ClientHello {
  uint16_t              version = TLS1_2_VERSION;
  std::vector<uint16_t> cipher_suites;
  std::vector<uint8_t>  extensions;

  ClientHello(std::initializer_list<uint16_t> suites) : cipher_suites(suites) {}

  // Adds a supported_versions extension offering the versions.
  ClientHello &
  offers(std::initializer_list<uint16_t> versions)
  {
    std::vector<uint8_t> body;

    // The list has a one-byte length.
    body.push_back(static_cast<uint8_t>(2 * versions.size()));
    for (uint16_t version : versions) {
      put_u16(body, version);
    }
    put_extension(extensions, TLSEXT_TYPE_supported_versions, body);
    return *this;
  }

  ClientHello &
  tls13()
  {
    return offers({TLS1_3_VERSION, TLS1_2_VERSION});
  }

  ClientHello &
  schemes(std::initializer_list<uint16_t> list)
  {
    put_extension(extensions, TLSEXT_TYPE_signature_algorithms, signature_algorithms(list));
    return *this;
  }
};

// The server's side of the connection.
struct Server {
  const char *context_ciphers    = WITH_RSA_KEY_EXCHANGE;
  const char *connection_ciphers = nullptr; ///< The connection's own list, as sni.yaml sets it, if any.
  uint16_t    max_version        = 0;       ///< The connection's maximum version; 0 for the library's.
  bool        no_tls13           = false;   ///< Whether SSL_OP_NO_TLSv1_3 is set.
};

// Whether the server can use an RSA certificate with the client, as isClientRsaCapable tells.
bool
rsa_capable(ClientHello const &hello, Server const &server = {})
{
  std::unique_ptr<SSL_CTX, SslCtxDeleter> ctx{SSL_CTX_new(TLS_method())};

  REQUIRE(ctx != nullptr);
  REQUIRE(SSL_CTX_set_strict_cipher_list(ctx.get(), server.context_ciphers) == 1);

  std::unique_ptr<SSL, SslDeleter> ssl{SSL_new(ctx.get())};
  std::vector<uint8_t>             cipher_suites;

  REQUIRE(ssl != nullptr);
  if (server.connection_ciphers != nullptr) {
    REQUIRE(SSL_set_strict_cipher_list(ssl.get(), server.connection_ciphers) == 1);
  }
  if (server.max_version != 0) {
    REQUIRE(SSL_set_max_proto_version(ssl.get(), server.max_version) == 1);
  }
  if (server.no_tls13) {
    SSL_set_options(ssl.get(), SSL_OP_NO_TLSv1_3);
  }
  for (uint16_t suite : hello.cipher_suites) {
    put_u16(cipher_suites, suite);
  }

  SSL_CLIENT_HELLO client_hello{};

  client_hello.ssl               = ssl.get();
  client_hello.version           = hello.version;
  client_hello.cipher_suites     = cipher_suites.data();
  client_hello.cipher_suites_len = cipher_suites.size();
  client_hello.extensions        = hello.extensions.data();
  client_hello.extensions_len    = hello.extensions.size();
  return BoringSSLUtils::isClientRsaCapable(&client_hello);
}
} // namespace

TEST_CASE("A TLS 1.2 client that offers only ECDSA suites can't use RSA, whatever schemes it lists", "[ssl][boringssl]")
{
  ClientHello hello{ECDHE_ECDSA_AES128_GCM};

  hello.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK_FALSE(rsa_capable(hello));
}

TEST_CASE("A TLS 1.2 client that offers ECDHE with RSA can use RSA only if it accepts an RSA signature", "[ssl][boringssl]")
{
  ClientHello accepts{GREASE, ECDHE_ECDSA_AES128_GCM, ECDHE_RSA_AES128_GCM};
  ClientHello accepts_pss{ECDHE_RSA_AES128_GCM};
  ClientHello refuses{ECDHE_RSA_AES128_GCM};

  accepts.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PKCS1_SHA256});
  accepts_pss.schemes({SSL_SIGN_RSA_PSS_RSAE_SHA256});
  refuses.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_ED25519});
  CHECK(rsa_capable(accepts));
  CHECK(rsa_capable(accepts_pss));
  CHECK_FALSE(rsa_capable(refuses));
}

TEST_CASE("A TLS 1.2 client that offers RSA key exchange can use RSA, whatever schemes it lists", "[ssl][boringssl]")
{
  ClientHello hello{RSA_AES128_GCM};

  hello.schemes({SSL_SIGN_ECDSA_SECP256R1_SHA256});
  CHECK(rsa_capable(hello));
}

TEST_CASE("A TLS 1.2 client without signature_algorithms that offers ECDHE with RSA can use RSA", "[ssl][boringssl]")
{
  CHECK(rsa_capable(ClientHello{ECDHE_RSA_AES128_GCM}));
}

TEST_CASE("Only suites the connection enables count, by the connection's own list where it has one", "[ssl][boringssl]")
{
  ClientHello hello{RSA_AES128_GCM};

  hello.schemes({SSL_SIGN_ECDSA_SECP256R1_SHA256});
  CHECK_FALSE(rsa_capable(hello, {.context_ciphers = WITHOUT_RSA_KEY_EXCHANGE}));
  CHECK(rsa_capable(hello, {.context_ciphers = WITHOUT_RSA_KEY_EXCHANGE, .connection_ciphers = WITH_RSA_KEY_EXCHANGE}));
  CHECK_FALSE(rsa_capable(hello, {.context_ciphers = WITH_RSA_KEY_EXCHANGE, .connection_ciphers = WITHOUT_RSA_KEY_EXCHANGE}));
}

TEST_CASE("A suite newer than the client's version doesn't count", "[ssl][boringssl]")
{
  ClientHello gcm{ECDHE_RSA_AES128_GCM};
  ClientHello cbc{ECDHE_RSA_AES128_SHA};

  // The AES-GCM suites need TLS 1.2; the CBC suite works with TLS 1.0.
  gcm.version = TLS1_VERSION;
  cbc.version = TLS1_VERSION;
  CHECK_FALSE(rsa_capable(gcm, {.context_ciphers = "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-SHA"}));
  CHECK(rsa_capable(cbc, {.context_ciphers = "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-SHA"}));
}

TEST_CASE("Over TLS 1.3, a client can use RSA only if it accepts RSA-PSS, whatever TLS 1.2 suites it offers", "[ssl][boringssl]")
{
  ClientHello pss{TLS13_AES_128_GCM};
  ClientHello pkcs1{TLS13_AES_128_GCM, ECDHE_RSA_AES128_GCM, RSA_AES128_GCM};

  pss.tls13().schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA256});
  pkcs1.tls13().schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_RSA_PKCS1_SHA384});
  CHECK(rsa_capable(pss));
  CHECK_FALSE(rsa_capable(pkcs1));
}

TEST_CASE("A client that offers TLS 1.3 negotiates it whatever legacy version its ClientHello names", "[ssl][boringssl]")
{
  ClientHello pss{TLS13_AES_128_GCM};

  pss.version = TLS1_VERSION;
  pss.tls13().schemes({SSL_SIGN_RSA_PSS_RSAE_SHA256});
  CHECK(rsa_capable(pss));
}

TEST_CASE("The TLS 1.2 rules apply when the connection won't negotiate TLS 1.3", "[ssl][boringssl]")
{
  ClientHello offers_tls13{TLS13_AES_128_GCM, ECDHE_RSA_AES128_GCM};
  ClientHello offers_tls12{TLS13_AES_128_GCM, ECDHE_RSA_AES128_GCM};

  offers_tls13.tls13().schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PKCS1_SHA256});
  offers_tls12.offers({TLS1_2_VERSION}).schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK_FALSE(rsa_capable(offers_tls13));
  CHECK(rsa_capable(offers_tls13, {.max_version = TLS1_2_VERSION}));
  CHECK(rsa_capable(offers_tls13, {.no_tls13 = true}));
  CHECK(rsa_capable(offers_tls12));
}

TEST_CASE("A TLS 1.3 client without signature_algorithms counts as able to use RSA, as it fails the handshake anyway",
          "[ssl][boringssl]")
{
  ClientHello hello{TLS13_AES_128_GCM};

  hello.tls13();
  CHECK(rsa_capable(hello));
}

TEST_CASE("A client whose signature_algorithms can't be parsed counts as able to use RSA", "[ssl][boringssl]")
{
  std::vector<uint8_t> short_list;
  std::vector<uint8_t> odd_length;
  std::vector<uint8_t> trailing = signature_algorithms({SSL_SIGN_ECDSA_SECP384R1_SHA384});

  // The list claims four bytes but holds two.
  put_u16(short_list, 4);
  put_u16(short_list, SSL_SIGN_ECDSA_SECP384R1_SHA384);
  // The list holds three bytes, not a whole number of schemes.
  put_u16(odd_length, 3);
  put_u16(odd_length, SSL_SIGN_ECDSA_SECP384R1_SHA384);
  odd_length.push_back(0x05);
  // A byte follows the list.
  trailing.push_back(0x00);

  for (auto const &body : {short_list, odd_length, trailing}) {
    ClientHello hello{ECDHE_ECDSA_AES128_GCM};

    put_extension(hello.extensions, TLSEXT_TYPE_signature_algorithms, body);
    CHECK(rsa_capable(hello));
  }
}
#endif
