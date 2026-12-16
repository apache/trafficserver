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
#include <catch2/generators/catch_generators.hpp>

#ifdef OPENSSL_IS_BORINGSSL
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>

namespace
{
// Cipher suite values (RFC 5288, RFC 5289, RFC 4492, RFC 8446).
constexpr uint16_t ECDHE_ECDSA_AES128_GCM = 0xc02b;
constexpr uint16_t ECDHE_ECDSA_AES128_SHA = 0xc009;
constexpr uint16_t ECDHE_RSA_AES128_GCM   = 0xc02f;
constexpr uint16_t ECDHE_RSA_AES128_SHA   = 0xc013;
constexpr uint16_t RSA_AES128_GCM         = 0x009c;
constexpr uint16_t TLS13_AES_128_GCM      = 0x1301;
// A GREASE value (RFC 8701), which names no cipher suite.
constexpr uint16_t GREASE = 0x0a0a;

// Lists of suites the server enables, with and without RSA key exchange.
constexpr char WITH_RSA_KEY_EXCHANGE[]    = "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:AES128-GCM-SHA256";
constexpr char WITHOUT_RSA_KEY_EXCHANGE[] = "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256";
// A list of suites for TLS 1.2 and for earlier versions.
constexpr char ALL_VERSIONS[] =
  "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES128-SHA";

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

struct EvpPkeyDeleter {
  void
  operator()(EVP_PKEY *key) const
  {
    EVP_PKEY_free(key);
  }
};

struct EvpPkeyCtxDeleter {
  void
  operator()(EVP_PKEY_CTX *ctx) const
  {
    EVP_PKEY_CTX_free(ctx);
  }
};

using RsaKey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;

// Returns a new RSA key with the number of bits.
RsaKey
generate_rsa_key(int bits)
{
  std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter> ctx{EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr)};
  EVP_PKEY                                        *key = nullptr;

  REQUIRE(ctx != nullptr);
  REQUIRE(EVP_PKEY_keygen_init(ctx.get()) == 1);
  REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), bits) == 1);
  REQUIRE(EVP_PKEY_keygen(ctx.get(), &key) == 1);
  return RsaKey{key};
}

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
  uint16_t    min_version        = 0;       ///< The connection's minimum version; 0 for the library's.
  uint16_t    max_version        = 0;       ///< The connection's maximum version; 0 for the library's.
  uint32_t    options            = 0;       ///< SSL_OP_NO_* options that disable versions.
};

// Whether the server can use an RSA certificate with the client, with the RSA key if there is one, as isClientRsaCapable
// tells.
bool
rsa_capable(ClientHello const &hello, Server const &server = {}, const EVP_PKEY *rsa_key = nullptr)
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
  if (server.min_version != 0) {
    REQUIRE(SSL_set_min_proto_version(ssl.get(), server.min_version) == 1);
  }
  if (server.max_version != 0) {
    REQUIRE(SSL_set_max_proto_version(ssl.get(), server.max_version) == 1);
  }
  SSL_set_options(ssl.get(), server.options);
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
  return BoringSSLUtils::isClientRsaCapable(&client_hello, rsa_key);
}

constexpr bool CAN_USE_RSA  = true;  ///< The server may complete a handshake with the client on an RSA certificate.
constexpr bool CANT_USE_RSA = false; ///< The server can't complete a handshake with the client on an RSA certificate.
constexpr bool TOO_SMALL    = true;  ///< The key is too small for some RSA scheme.
constexpr bool LARGE_ENOUGH = false; ///< The key is large enough for every RSA scheme.

// The RSA key of the certificate chosen for the client.
enum class Key {
  NONE,      ///< No key chosen: RSA keys in general.
  BITS_1024, ///< Too small for RSA-PSS with SHA-512, which needs 130 bytes, but not with SHA-384, which needs 98.
  BITS_2048, ///< Large enough for every RSA scheme.
};

// Returns the key, generated once per run.
const EVP_PKEY *
rsa_key(Key key)
{
  static RsaKey const bits_1024 = generate_rsa_key(1024);
  static RsaKey const bits_2048 = generate_rsa_key(2048);

  switch (key) {
  case Key::NONE:
    return nullptr;
  case Key::BITS_1024:
    return bits_1024.get();
  case Key::BITS_2048:
    return bits_2048.get();
  }
  return nullptr;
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
  CHECK_FALSE(rsa_capable(gcm, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION}));
  CHECK(rsa_capable(cbc, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION}));
}

TEST_CASE("A suite newer than the version the server allows doesn't count", "[ssl][boringssl]")
{
  ClientHello hello{ECDHE_RSA_AES128_GCM, ECDHE_ECDSA_AES128_SHA};

  hello.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION}));
  CHECK_FALSE(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION, .max_version = TLS1_1_VERSION}));
}

TEST_CASE("Before TLS 1.2, a client that offers ECDHE with RSA can use RSA, whatever schemes it lists", "[ssl][boringssl]")
{
  ClientHello hello{ECDHE_RSA_AES128_SHA};

  hello.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384});
  CHECK_FALSE(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION}));
  CHECK(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION, .max_version = TLS1_1_VERSION}));
}

TEST_CASE("With supported_versions, the ClientHello's legacy version doesn't limit the suites", "[ssl][boringssl]")
{
  ClientHello hello{ECDHE_RSA_AES128_GCM};

  hello.version = TLS1_1_VERSION;
  hello.offers({TLS1_2_VERSION}).schemes({SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK(rsa_capable(hello));
}

TEST_CASE("A 1024-bit RSA key is too small for some RSA scheme, and a 2048-bit key for none", "[ssl][boringssl]")
{
  auto const [description, key, is_too_small] = GENERATE(table<char const *, Key, bool>({
    {"1024-bit key", Key::BITS_1024, TOO_SMALL   },
    {"2048-bit key", Key::BITS_2048, LARGE_ENOUGH},
  }));
  CAPTURE(description);

  CHECK(BoringSSLUtils::isRsaKeyTooSmallForSomeScheme(rsa_key(key)) == is_too_small);
}

struct KeySizeCase {
  char const *description; ///< What the case exercises.
  ClientHello hello;       ///< The client's ClientHello.
  Key         key;         ///< The RSA key chosen for the client.
  bool        can_use_rsa; ///< Whether the server may complete a handshake with the client on that key.
};

TEST_CASE("With the RSA key given, only the RSA-PSS schemes it is large enough for count", "[ssl][boringssl]")
{
  ClientHello const tls13_sha512 =
    ClientHello{TLS13_AES_128_GCM}.tls13().schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA512});
  ClientHello const tls13_sha512_or_sha384 =
    ClientHello{TLS13_AES_128_GCM}.tls13().schemes({SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PSS_RSAE_SHA384});
  ClientHello const ecdhe_sha512 =
    ClientHello{ECDHE_RSA_AES128_GCM}.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA512});
  // The library checks the key's size only for RSA-PSS.
  ClientHello const ecdhe_pss_or_pkcs1 =
    ClientHello{ECDHE_RSA_AES128_GCM}.schemes({SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PKCS1_SHA512});
  // With RSA key exchange, the server signs nothing.
  ClientHello const rsa_key_exchange = ClientHello{RSA_AES128_GCM}.schemes({SSL_SIGN_RSA_PSS_RSAE_SHA512});

  auto const test = GENERATE_COPY(values<KeySizeCase>({
    {"TLS 1.3, RSA-PSS only with SHA-512, no key",                         tls13_sha512,           Key::NONE,      CAN_USE_RSA },
    {"TLS 1.3, RSA-PSS only with SHA-512, 2048-bit key",                   tls13_sha512,           Key::BITS_2048, CAN_USE_RSA },
    {"TLS 1.3, RSA-PSS only with SHA-512, 1024-bit key",                   tls13_sha512,           Key::BITS_1024, CANT_USE_RSA},
    {"TLS 1.3, RSA-PSS with SHA-512 or SHA-384, 1024-bit key",             tls13_sha512_or_sha384, Key::BITS_1024, CAN_USE_RSA },
    {"TLS 1.2, ECDHE, RSA-PSS only with SHA-512, 2048-bit key",            ecdhe_sha512,           Key::BITS_2048, CAN_USE_RSA },
    {"TLS 1.2, ECDHE, RSA-PSS only with SHA-512, 1024-bit key",            ecdhe_sha512,           Key::BITS_1024, CANT_USE_RSA},
    {"TLS 1.2, ECDHE, RSA-PSS or PKCS#1 with SHA-512, 1024-bit key",       ecdhe_pss_or_pkcs1,     Key::BITS_1024, CAN_USE_RSA },
    {"TLS 1.2, RSA key exchange, RSA-PSS only with SHA-512, 1024-bit key", rsa_key_exchange,       Key::BITS_1024, CAN_USE_RSA },
  }));
  CAPTURE(test.description, test.key);

  CHECK(rsa_capable(test.hello, {}, rsa_key(test.key)) == test.can_use_rsa);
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
  CHECK(rsa_capable(offers_tls13, {.options = SSL_OP_NO_TLSv1_3}));
  CHECK(rsa_capable(offers_tls12));
}

TEST_CASE("A version the server disables ends the range of versions it allows", "[ssl][boringssl]")
{
  ClientHello hello{TLS13_AES_128_GCM, ECDHE_RSA_AES128_SHA};

  hello.offers({TLS1_3_VERSION, TLS1_2_VERSION, TLS1_1_VERSION}).schemes({SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK_FALSE(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_1_VERSION}));
  // TLS 1.1 is the only version left, as TLS 1.3 is above the disabled TLS 1.2.
  CHECK(rsa_capable(hello, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_1_VERSION, .options = SSL_OP_NO_TLSv1_2}));
}

TEST_CASE("A client with no version in common with the server counts as able to use RSA, as it fails the handshake anyway",
          "[ssl][boringssl]")
{
  ClientHello legacy{ECDHE_ECDSA_AES128_SHA};
  ClientHello listed{ECDHE_ECDSA_AES128_SHA};

  legacy.version = TLS1_VERSION;
  listed.offers({TLS1_1_VERSION});
  CHECK(rsa_capable(legacy, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_2_VERSION}));
  CHECK(rsa_capable(listed, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_2_VERSION}));
  // The server's minimum version is disabled, so its range starts above TLS 1.0.
  CHECK(rsa_capable(legacy, {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION, .options = SSL_OP_NO_TLSv1}));
  // Every version is disabled.
  CHECK(rsa_capable(
    ClientHello{ECDHE_ECDSA_AES128_SHA},
    {.context_ciphers = ALL_VERSIONS, .min_version = TLS1_2_VERSION, .options = SSL_OP_NO_TLSv1_2 | SSL_OP_NO_TLSv1_3}));
}

TEST_CASE("Without supported_versions, a client offers at most TLS 1.2, whatever version its ClientHello names", "[ssl][boringssl]")
{
  ClientHello hello{ECDHE_RSA_AES128_GCM};

  // Over TLS 1.3, the client couldn't use RSA without RSA-PSS.
  hello.version = TLS1_3_VERSION;
  hello.schemes({SSL_SIGN_RSA_PKCS1_SHA256});
  CHECK(rsa_capable(hello));
}

TEST_CASE("A stray byte at the end of supported_versions fails the handshake only if it comes before the version",
          "[ssl][boringssl]")
{
  ClientHello tls13{TLS13_AES_128_GCM};
  ClientHello tls12{TLS13_AES_128_GCM};

  // Each list holds a version and a stray byte. TLS 1.3 is found before the stray byte; looking for it in the second list
  // reaches the stray byte first.
  put_extension(tls13.extensions, TLSEXT_TYPE_supported_versions, {3, 0x03, 0x04, 0x05});
  put_extension(tls12.extensions, TLSEXT_TYPE_supported_versions, {3, 0x03, 0x03, 0x05});
  tls13.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384});
  tls12.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384});
  CHECK_FALSE(rsa_capable(tls13));
  CHECK(rsa_capable(tls12));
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
  std::vector<uint8_t> empty;
  std::vector<uint8_t> short_list;
  std::vector<uint8_t> odd_length;
  std::vector<uint8_t> trailing = signature_algorithms({SSL_SIGN_ECDSA_SECP384R1_SHA384});

  // The list holds no scheme.
  put_u16(empty, 0);
  // The list claims four bytes but holds two.
  put_u16(short_list, 4);
  put_u16(short_list, SSL_SIGN_ECDSA_SECP384R1_SHA384);
  // The list holds three bytes, not a whole number of schemes.
  put_u16(odd_length, 3);
  put_u16(odd_length, SSL_SIGN_ECDSA_SECP384R1_SHA384);
  odd_length.push_back(0x05);
  // A byte follows the list.
  trailing.push_back(0x00);

  for (auto const &body : {empty, short_list, odd_length, trailing}) {
    ClientHello hello{ECDHE_ECDSA_AES128_GCM};

    put_extension(hello.extensions, TLSEXT_TYPE_signature_algorithms, body);
    CHECK(rsa_capable(hello));
  }
}

TEST_CASE("A byte after the supported_versions list fails the handshake", "[ssl][boringssl]")
{
  ClientHello hello{TLS13_AES_128_GCM};

  put_extension(hello.extensions, TLSEXT_TYPE_supported_versions, {2, 0x03, 0x04, 0x00});
  hello.schemes({SSL_SIGN_ECDSA_SECP384R1_SHA384});
  CHECK(rsa_capable(hello));
}

TEST_CASE("Before TLS 1.2, only the length of signature_algorithms has to be right", "[ssl][boringssl]")
{
  std::vector<uint8_t> odd_length;
  std::vector<uint8_t> trailing = signature_algorithms({SSL_SIGN_ECDSA_SECP384R1_SHA384});

  // The list holds three bytes, not a whole number of schemes.
  put_u16(odd_length, 3);
  put_u16(odd_length, SSL_SIGN_ECDSA_SECP384R1_SHA384);
  odd_length.push_back(0x05);
  // A byte follows the list.
  trailing.push_back(0x00);

  ClientHello odd{ECDHE_ECDSA_AES128_SHA};
  ClientHello misframed{ECDHE_ECDSA_AES128_SHA};
  Server      tls11{.context_ciphers = ALL_VERSIONS, .min_version = TLS1_VERSION, .max_version = TLS1_1_VERSION};

  put_extension(odd.extensions, TLSEXT_TYPE_signature_algorithms, odd_length);
  put_extension(misframed.extensions, TLSEXT_TYPE_signature_algorithms, trailing);
  CHECK_FALSE(rsa_capable(odd, tls11));
  CHECK(rsa_capable(misframed, tls11));
}
#endif
