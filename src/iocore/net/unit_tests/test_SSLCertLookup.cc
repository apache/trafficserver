/** @file

  Catch based unit tests for SSLCertLookup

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

#include "../P_SSLCertLookup.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <memory>
#include <set>

#include <openssl/ssl.h>

#include <cstddef>
#include <optional>
#include <string>

TEST_CASE("SSLCertLookup handles high-bit bytes while normalizing hostnames")
{
  constexpr auto HIGH_ORDER_BIT = static_cast<char>(0x80);

  SSLCertLookup lookup;
  auto         *ctx = SSL_CTX_new(SSLv23_server_method());
  REQUIRE(ctx != nullptr);

  SSLCertContext context(ctx);

  std::string cert_name{"High"};
  cert_name.push_back(HIGH_ORDER_BIT);
  cert_name.append(".Example.Com");

  std::string lookup_name{"hIGH"};
  lookup_name.push_back(HIGH_ORDER_BIT);
  lookup_name.append(".eXAMPLE.cOM");

  REQUIRE(lookup.insert(cert_name.c_str(), context) >= 0);

  SSLCertContext *matched = lookup.find(lookup_name);
  REQUIRE(matched != nullptr);
  CHECK(matched->getCtx().get() == ctx);
}

// The lookup keeps contexts of each key type apart only on BoringSSL builds.
#ifdef OPENSSL_IS_BORINGSSL
#include "tscore/ink_inet.h"

#include <memory>

namespace
{
// The endpoint the text names, with a port if the text has one.
IpEndpoint
endpoint(const char *text)
{
  IpEndpoint address;

  REQUIRE(ats_ip_pton(text, &address) == 0);
  return address;
}

// A context of the key type, with a TLS context of its own so that lookups can be told apart.
SSLCertContext
typed_context(SSLCertContextType type)
{
  shared_SSL_CTX ctx{SSL_CTX_new(TLS_server_method()), SSL_CTX_free};

  REQUIRE(ctx != nullptr);
  return SSLCertContext(ctx, type, std::make_shared<SSLMultiCertConfigParams>());
}

// The TLS context a lookup found, or null if it found none.
SSL_CTX *
found(SSLCertContext *cc)
{
  return cc != nullptr ? cc->getCtx().get() : nullptr;
}
} // namespace

TEST_CASE("find_for_client gives a client classified as RSA the RSA context of an address entry that has both")
{
  SSLCertLookup  lookup;
  SSLCertContext rsa = typed_context(SSLCertContextType::RSA);
  SSLCertContext ec  = typed_context(SSLCertContextType::EC);

  REQUIRE(lookup.insert(endpoint("127.0.0.1"), rsa) >= 0);
  REQUIRE(lookup.insert(endpoint("127.0.0.1"), ec) >= 0);
  CHECK(found(lookup.find_for_client(endpoint("127.0.0.1:443"), SSLCertContextType::RSA)) == rsa.getCtx().get());
}

TEST_CASE("find_for_client keeps a client classified as RSA on the address and port entry")
{
  SECTION("an RSA entry for the address and port over an EC entry for the address")
  {
    SSLCertLookup  lookup;
    SSLCertContext rsa = typed_context(SSLCertContextType::RSA);
    SSLCertContext ec  = typed_context(SSLCertContextType::EC);

    REQUIRE(lookup.insert(endpoint("127.0.0.1:443"), rsa) >= 0);
    REQUIRE(lookup.insert(endpoint("127.0.0.1"), ec) >= 0);
    CHECK(found(lookup.find_for_client(endpoint("127.0.0.1:443"), SSLCertContextType::RSA)) == rsa.getCtx().get());
  }

  SECTION("an EC entry for the address and port over an RSA entry for the address")
  {
    SSLCertLookup  lookup;
    SSLCertContext ec  = typed_context(SSLCertContextType::EC);
    SSLCertContext rsa = typed_context(SSLCertContextType::RSA);

    REQUIRE(lookup.insert(endpoint("127.0.0.1:443"), ec) >= 0);
    REQUIRE(lookup.insert(endpoint("127.0.0.1"), rsa) >= 0);
    CHECK(found(lookup.find_for_client(endpoint("127.0.0.1:443"), SSLCertContextType::RSA)) == ec.getCtx().get());
  }
}

TEST_CASE("find_for_client gives a client classified as RSA the EC context of an entry without an RSA one")
{
  SSLCertLookup  lookup;
  SSLCertContext ec = typed_context(SSLCertContextType::EC);

  REQUIRE(lookup.insert(endpoint("127.0.0.1"), ec) >= 0);
  CHECK(found(lookup.find_for_client(endpoint("127.0.0.1:443"), SSLCertContextType::RSA)) == ec.getCtx().get());
}

TEST_CASE("find_for_client finds nothing for an address without an entry")
{
  SSLCertLookup  lookup;
  SSLCertContext rsa = typed_context(SSLCertContextType::RSA);

  REQUIRE(lookup.insert(endpoint("127.0.0.1"), rsa) >= 0);
  CHECK(lookup.find_for_client(endpoint("127.0.0.2:443"), SSLCertContextType::RSA) == nullptr);
  CHECK(lookup.find_for_client(endpoint("127.0.0.2:443"), SSLCertContextType::EC) == nullptr);
}

TEST_CASE("find_for_client gives a client classified as EC an EC context before an RSA one for a more specific entry")
{
  SSLCertLookup  lookup;
  SSLCertContext rsa = typed_context(SSLCertContextType::RSA);
  SSLCertContext ec  = typed_context(SSLCertContextType::EC);

  REQUIRE(lookup.insert(endpoint("127.0.0.1:443"), rsa) >= 0);
  REQUIRE(lookup.insert(endpoint("127.0.0.1"), ec) >= 0);
  CHECK(found(lookup.find_for_client(endpoint("127.0.0.1:443"), SSLCertContextType::EC)) == ec.getCtx().get());
}
#endif

TEST_CASE("SSLCertLookup finds secret policies for each certificate type")
{
  auto                                      ctx_type = GENERATE(SSLCertContextType::RSA, SSLCertContextType::EC);
  auto                                      name     = GENERATE("*", "www.example.com", "*.example.com");
  auto                                      policy   = std::make_shared<SSLMultiCertConfigParams>();
  auto                                      secret   = "/certs/server.pem";
  SSLCertLookup                             lookup;
  std::set<shared_SSLMultiCertConfigParams> policies;

  CAPTURE(ctx_type, name);
  REQUIRE(lookup.insert(name, SSLCertContext(nullptr, ctx_type, policy)) >= 0);
  lookup.register_cert_secrets({secret}, policy);

  lookup.getPolicies("unknown-secret", policies);
  CHECK(policies.empty());

  lookup.getPolicies(secret, policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{policy});
}

TEST_CASE("SSLCertLookup deduplicates policies registered for multiple certificate secrets")
{
  auto                                      policy = std::make_shared<SSLMultiCertConfigParams>();
  SSLCertLookup                             lookup;
  std::set<shared_SSLMultiCertConfigParams> policies;

  lookup.register_cert_secrets({"/certs/server.rsa.pem", "/certs/server.ec.pem"}, policy);
  lookup.register_cert_secrets({"/certs/server.rsa.pem", "/certs/server.ec.pem"}, policy);

  lookup.getPolicies("/certs/server.rsa.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{policy});
  lookup.getPolicies("/certs/server.ec.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{policy});
}

#ifdef OPENSSL_IS_BORINGSSL
TEST_CASE("SSLCertLookup isolates secret policies with the same name in different certificate stores")
{
  auto          name             = GENERATE("*", "www.example.com", "*.example.com");
  bool          is_shared_policy = GENERATE(false, true);
  auto          rsa_policy       = std::make_shared<SSLMultiCertConfigParams>();
  auto          ec_policy        = is_shared_policy ? rsa_policy : std::make_shared<SSLMultiCertConfigParams>();
  SSLCertLookup lookup;
  std::set<shared_SSLMultiCertConfigParams> policies;
  std::set<shared_SSLMultiCertConfigParams> expected{rsa_policy, ec_policy};

  CAPTURE(name, is_shared_policy);
  REQUIRE(lookup.insert(name, SSLCertContext(nullptr, SSLCertContextType::RSA, rsa_policy)) >= 0);
  REQUIRE(lookup.insert(name, SSLCertContext(nullptr, SSLCertContextType::EC, ec_policy)) >= 0);
  lookup.register_cert_secrets({"/certs/server.rsa.pem", "/certs/shared.pem"}, rsa_policy);
  lookup.register_cert_secrets({"/certs/server.ec.pem", "/certs/shared.pem"}, ec_policy);

  lookup.getPolicies("/certs/server.rsa.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{rsa_policy});
  policies.clear();
  lookup.getPolicies("/certs/server.ec.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{ec_policy});
  policies.clear();
  lookup.getPolicies("/certs/shared.pem", policies);
  CHECK(policies == expected);
}
#endif

TEST_CASE("SSLCertLookup does not include unrelated wildcard policies in secret updates")
{
  auto                                      exact_type      = GENERATE(SSLCertContextType::RSA, SSLCertContextType::EC);
  auto                                      wildcard_type   = GENERATE(SSLCertContextType::RSA, SSLCertContextType::EC);
  auto                                      exact_policy    = std::make_shared<SSLMultiCertConfigParams>();
  auto                                      wildcard_policy = std::make_shared<SSLMultiCertConfigParams>();
  SSLCertLookup                             lookup;
  std::set<shared_SSLMultiCertConfigParams> policies;

  CAPTURE(exact_type, wildcard_type);
  REQUIRE(lookup.insert("www.example.com", SSLCertContext(nullptr, exact_type, exact_policy)) >= 0);
  REQUIRE(lookup.insert("*.example.com", SSLCertContext(nullptr, wildcard_type, wildcard_policy)) >= 0);
  lookup.register_cert_secrets({"/certs/exact.pem"}, exact_policy);
  lookup.register_cert_secrets({"/certs/wildcard.pem"}, wildcard_policy);

  lookup.getPolicies("/certs/exact.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{exact_policy});
  policies.clear();
  lookup.getPolicies("/certs/wildcard.pem", policies);
  CHECK(policies == std::set<shared_SSLMultiCertConfigParams>{wildcard_policy});
}

constexpr std::size_t REPLACEMENT_INDEX = 2; ///< Position the update's replacement was built from.
constexpr std::size_t ROTATED_INDEX     = 1; ///< Position a rotation moved the name to.

TEST_CASE("SSLCertContext publishes a replacement only over the context it was built from")
{
  SSLCertContext context;
  auto const     first = shared_SSL_CTX(SSL_CTX_new(SSLv23_server_method()), SSL_CTX_free);
  REQUIRE(first != nullptr);
  context.setCtx(first, std::nullopt);

  SECTION("a replacement built from the current context is published with its position")
  {
    auto const expected = context.getCtxAndCertIndex().first;
    REQUIRE(expected.get() == first.get());

    auto const replacement = shared_SSL_CTX(SSL_CTX_new(SSLv23_server_method()), SSL_CTX_free);
    REQUIRE(replacement != nullptr);
    CHECK(context.setCtxIfCurrent(expected, replacement, REPLACEMENT_INDEX));
    CHECK(context.getCtxAndCertIndex().first.get() == replacement.get());
    CHECK(context.getCtxAndCertIndex().second == std::optional<std::size_t>{REPLACEMENT_INDEX});
  }

  SECTION("a whole-entry replacement is refused after a rotation moved the name to one certificate, which stays in place")
  {
    auto const expected = context.getCtxAndCertIndex().first;

    auto const rotated = shared_SSL_CTX(SSL_CTX_new(SSLv23_server_method()), SSL_CTX_free);
    REQUIRE(rotated != nullptr);
    context.setCtx(rotated, ROTATED_INDEX);

    auto const replacement = shared_SSL_CTX(SSL_CTX_new(SSLv23_server_method()), SSL_CTX_free);
    REQUIRE(replacement != nullptr);
    CHECK_FALSE(context.setCtxIfCurrent(expected, replacement, std::nullopt));
    CHECK(context.getCtxAndCertIndex().first.get() == rotated.get());
    CHECK(context.getCtxAndCertIndex().second == std::optional<std::size_t>{ROTATED_INDEX});
  }
}
