/** @file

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

#ifndef LIBINKNET_UNIT_TEST_DIR
#error please set LIBINKNET_UNIT_TEST_DIR
#endif

#define _STR(s)  #s
#define _XSTR(s) _STR(s)

#include "../P_SSLUtils.h"

#include "iocore/net/TLSBasicSupport.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <openssl/ssl.h>

#include <array>
#include <memory>
#include <string>

namespace
{
class TestTLSBasicSupport : public TLSBasicSupport
{
public:
  std::string offered_signature_algorithms;

protected:
  SSL *
  _get_ssl_object() const override
  {
    return reinterpret_cast<SSL *>(const_cast<TestTLSBasicSupport *>(this));
  }

  ssl_curve_id
  _get_tls_curve() const override
  {
    return 0;
  }

  std::string_view
  _get_tls_group() const override
  {
    return {};
  }

  std::string
  _get_tls_offered_signature_algorithms() const override
  {
    return offered_signature_algorithms;
  }

  bool
  _is_tls_handshake_complete() const override
  {
    return false;
  }

  std::string
  _get_tls_negotiated_signature_algorithm() const override
  {
    return {};
  }

  int
  _verify_certificate(X509_STORE_CTX *) override
  {
    return 0;
  }
};

class SSLBoundTLSBasicSupport : public TestTLSBasicSupport
{
public:
  explicit SSLBoundTLSBasicSupport(SSL *ssl) : _ssl(ssl) {}

protected:
  SSL *
  _get_ssl_object() const override
  {
    return _ssl;
  }

private:
  SSL *_ssl;
};

constexpr int NO_LIMIT = -1; ///< The setting is not specified.
constexpr int V1_0     = 0;
constexpr int V1_1     = 1;
constexpr int V1_2     = 2;
constexpr int V1_3     = 3;

constexpr uint64_t NO_VERSION_MASK = SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 | SSL_OP_NO_TLSv1_2 | SSL_OP_NO_TLSv1_3;

/// What proxy.config.ssl.TLSv1 and proxy.config.ssl.TLSv1_1 add to a context by default.
constexpr uint64_t DEFAULT_OPTIONS = SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1;

struct VersionRangeCase {
  char const *description;  ///< What the case exercises.
  uint64_t    options;      ///< The versions that the global settings disable one by one.
  int         global_min;   ///< The global minimum.
  int         global_max;   ///< The global maximum.
  int         min;          ///< The minimum for the connection.
  int         max;          ///< The maximum for the connection.
  int         expected_min; ///< The lowest version that the connection accepts.
  int         expected_max; ///< The highest version that the connection accepts.
};
} // namespace

TEST_CASE("A TLS version range keeps the global limit for the end that it does not specify", "[TLSBasicSupport]")
{
  auto const test = GENERATE(values<VersionRangeCase>({
    {"both ends",                             DEFAULT_OPTIONS,                     V1_2,     V1_2,     V1_0,     V1_1,     V1_0, V1_1},
    {"maximum over default versions",         DEFAULT_OPTIONS,                     V1_0,     NO_LIMIT, NO_LIMIT, V1_2,     V1_2, V1_2},
    {"highest maximum over default versions", DEFAULT_OPTIONS,                     V1_0,     NO_LIMIT, NO_LIMIT, V1_3,     V1_2, V1_3},
    {"maximum over a global minimum",         0,                                   V1_3,     NO_LIMIT, NO_LIMIT, V1_3,     V1_3, V1_3},
    {"maximum below the global minimum",      0,                                   V1_3,     NO_LIMIT, NO_LIMIT, V1_2,     V1_2, V1_2},
    {"maximum above the global maximum",      DEFAULT_OPTIONS,                     NO_LIMIT, V1_2,     NO_LIMIT, V1_3,     V1_2, V1_3},
    {"minimum over default versions",         DEFAULT_OPTIONS,                     V1_0,     NO_LIMIT, V1_3,     NO_LIMIT, V1_3, V1_3},
    {"lowest minimum over default versions",  DEFAULT_OPTIONS,                     V1_0,     NO_LIMIT, V1_0,     NO_LIMIT, V1_0, V1_3},
    {"minimum over a global maximum",         0,                                   V1_0,     V1_2,     V1_1,     NO_LIMIT, V1_1, V1_2},
    {"minimum with TLS 1.3 disabled",         DEFAULT_OPTIONS | SSL_OP_NO_TLSv1_3, V1_0,     NO_LIMIT, V1_2,     NO_LIMIT, V1_2, V1_2},
    {"minimum above the global maximum",      0,                                   V1_0,     V1_2,     V1_3,     NO_LIMIT, V1_3, V1_3},
    {"maximum with every version disabled",   NO_VERSION_MASK,                     V1_0,     NO_LIMIT, NO_LIMIT, V1_2,     V1_2, V1_2},
    {"minimum with every version disabled",   NO_VERSION_MASK,                     V1_0,     NO_LIMIT, V1_2,     NO_LIMIT, V1_2, V1_2},
  }));
  CAPTURE(test.description, test.options, test.global_min, test.global_max, test.min, test.max);

  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx{SSL_CTX_new(TLS_server_method()), SSL_CTX_free};
  REQUIRE(ctx != nullptr);
  SSL_CTX_clear_options(ctx.get(), NO_VERSION_MASK);
  SSL_CTX_set_options(ctx.get(), test.options);
  SSL_CTX_set_min_proto_version(ctx.get(), test.global_min == NO_LIMIT ? 0 : TLS1_VERSION + test.global_min);
  SSL_CTX_set_max_proto_version(ctx.get(), test.global_max == NO_LIMIT ? 0 : TLS1_VERSION + test.global_max);

  std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(ctx.get()), SSL_free};
  REQUIRE(ssl != nullptr);
  SSLBoundTLSBasicSupport tbs{ssl.get()};

  // The action runs again for the second ClientHello after a HelloRetryRequest.
  int const calls = GENERATE(1, 2);
  for (int i = 0; i < calls; ++i) {
    tbs.set_valid_tls_version_range(test.min, test.max);
  }

  CHECK(SSL_get_min_proto_version(ssl.get()) == TLS1_VERSION + test.expected_min);
  CHECK(SSL_get_max_proto_version(ssl.get()) == TLS1_VERSION + test.expected_max);
  CHECK((SSL_get_options(ssl.get()) & NO_VERSION_MASK) == 0);
}

TEST_CASE("TLS signature algorithms retain wire order and omit GREASE")
{
  std::array<uint16_t, 5> const algorithms{0x0403, 0x0a0a, 0x0804, 0x1a1a, 0xffff};

  CHECK(SSLFormatSignatureAlgorithms(algorithms) == "1027-2052-65535");
}

TEST_CASE("TLS signature algorithms containing only GREASE are empty")
{
  std::array<uint16_t, 3> const algorithms{0x0a0a, 0x5a5a, 0xfafa};

  CHECK(SSLFormatSignatureAlgorithms(algorithms).empty());
}

TEST_CASE("TLS signature algorithms retain non-GREASE reserved values")
{
  std::array<uint16_t, 1> const algorithms{0x1a2a};

  CHECK(SSLFormatSignatureAlgorithms(algorithms) == "6698");
}

TEST_CASE("TLS signature algorithms preserve an earlier capture when a later capture is empty")
{
  TestTLSBasicSupport support;

  support.capture_tls_offered_signature_algorithms("1027-2052");
  support.capture_tls_offered_signature_algorithms();

  CHECK(support.get_tls_offered_signature_algorithms() == "1027-2052");
}

TEST_CASE("TLS signature algorithms prefer a later non-empty capture")
{
  TestTLSBasicSupport support;

  support.capture_tls_offered_signature_algorithms("1027");
  support.offered_signature_algorithms = "1027-2052";
  support.capture_tls_offered_signature_algorithms();

  CHECK(support.get_tls_offered_signature_algorithms() == "1027-2052");
}

namespace
{
constexpr char TEST_SSL_DIR[] = _XSTR(LIBINKNET_UNIT_TEST_DIR) "/../../../../tests/uranium_tests/tls/ssl";

constexpr bool MATCHES  = true;  ///< The two contexts' leaves have the same key algorithm.
constexpr bool NO_MATCH = false; ///< They do not, or one of them has no leaf.

constexpr char const *NO_LEAF    = nullptr;             ///< A context without a leaf.
constexpr char const *RSA_LEAF   = "server.pem";        ///< A certificate with an RSA key.
constexpr char const *RSA_LEAF_2 = "signed-foo.pem";    ///< Another certificate with an RSA key.
constexpr char const *EC_LEAF    = "signed-foo-ec.pem"; ///< A certificate with an EC key.

struct LeafCase {
  char const *description; ///< What the case exercises.
  char const *first;       ///< Certificate file of the first context's leaf, or null for a context with none.
  char const *second;      ///< Certificate file of the second context's leaf, or null for a context with none.
  bool        matches;     ///< Whether the leaves have the same key algorithm.
};

using ContextPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

/// Returns a context whose leaf is the certificate in @a file, or one with no leaf if @a file is null.
ContextPtr
context_with_leaf(char const *file)
{
  ContextPtr ctx{SSL_CTX_new(TLS_server_method()), &SSL_CTX_free};

  REQUIRE(ctx != nullptr);
  if (file != nullptr) {
    REQUIRE(SSL_CTX_use_certificate_file(ctx.get(), (std::string{TEST_SSL_DIR} + "/" + file).c_str(), SSL_FILETYPE_PEM) == 1);
  }
  return ctx;
}
} // namespace

TEST_CASE("Contexts match when the leaves have the same key algorithm", "[ssl]")
{
  auto const test = GENERATE(values<LeafCase>({
    {"two RSA leaves",                 RSA_LEAF, RSA_LEAF_2, MATCHES },
    {"the same EC leaf",               EC_LEAF,  EC_LEAF,    MATCHES },
    {"an RSA and an EC leaf",          RSA_LEAF, EC_LEAF,    NO_MATCH},
    {"an EC and an RSA leaf",          EC_LEAF,  RSA_LEAF,   NO_MATCH},
    {"no leaf and an RSA leaf",        NO_LEAF,  RSA_LEAF,   NO_MATCH},
    {"an RSA leaf and no leaf",        RSA_LEAF, NO_LEAF,    NO_MATCH},
    {"two contexts that have no leaf", NO_LEAF,  NO_LEAF,    NO_MATCH},
  }));
  CAPTURE(test.description);

  auto first  = context_with_leaf(test.first);
  auto second = context_with_leaf(test.second);

  std::string const first_algorithm  = SSLContextLeafKeyAlgorithm(first.get());
  std::string const second_algorithm = SSLContextLeafKeyAlgorithm(second.get());

  CHECK((!first_algorithm.empty() && first_algorithm == second_algorithm) == test.matches);
  CHECK(first_algorithm.empty() == (test.first == NO_LEAF));
  CHECK(second_algorithm.empty() == (test.second == NO_LEAF));
}
