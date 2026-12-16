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
} // namespace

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
