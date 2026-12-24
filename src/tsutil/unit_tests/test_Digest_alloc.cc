/** @file

  Checks that ts::Digest and ts::Hmac allocate no more than reusing one context directly with the TLS library.

  The TLS library's allocator hooks must be installed before it allocates anything, so this test has its own main and
  runs as its own executable.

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

#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string_view>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "tsutil/Digest.h"

using ts::Digest;
using ts::DigestAlgorithm;
using ts::Hmac;

// BoringSSL and AWS-LC have no allocator hooks.
#if !defined(OPENSSL_IS_BORINGSSL) && !defined(OPENSSL_IS_AWSLC)
#define TS_DIGEST_ALLOC_HOOKS 1
#else
#define TS_DIGEST_ALLOC_HOOKS 0
#endif

#if OPENSSL_VERSION_NUMBER >= 0x30000000L && !defined(OPENSSL_IS_BORINGSSL) && !defined(OPENSSL_IS_AWSLC)
#define TS_DIGEST_ALLOC_PROVIDERS 1
#include <openssl/core_names.h>
#include <openssl/params.h>
#else
#define TS_DIGEST_ALLOC_PROVIDERS 0
#endif

namespace
{
std::atomic<long> openssl_allocations{0};
bool              hooks_installed = false;

#if TS_DIGEST_ALLOC_HOOKS
void *
counting_malloc(size_t n, char const *, int)
{
  openssl_allocations.fetch_add(1, std::memory_order_relaxed);
  return std::malloc(n);
}

void *
counting_realloc(void *p, size_t n, char const *, int)
{
  openssl_allocations.fetch_add(1, std::memory_order_relaxed);
  return std::realloc(p, n);
}

void
counting_free(void *p, char const *, int)
{
  std::free(p);
}
#endif

constexpr int              OPERATIONS = 1000;
constexpr std::string_view KEY        = "secret key";
constexpr std::string_view OTHER_KEY  = "a different, longer secret key";
constexpr std::string_view MESSAGE    = "http://www.example.com/some/path/to/object.jpg?query=value";

constexpr std::array<DigestAlgorithm, 4> ALGORITHMS = {DigestAlgorithm::MD5, DigestAlgorithm::SHA1, DigestAlgorithm::SHA256,
                                                       DigestAlgorithm::SHA512};

/// Run @a operation once to warm the thread's caches, then return the TLS library allocations per further call.
template <typename F>
double
allocations_per_operation(F &&operation)
{
  operation();
  long const before = openssl_allocations.load();
  for (int i = 0; i < OPERATIONS; ++i) {
    operation();
  }
  return static_cast<double>(openssl_allocations.load() - before) / OPERATIONS;
}

char const *
digest_name(DigestAlgorithm algorithm)
{
  switch (algorithm) {
  case DigestAlgorithm::MD5:
    return "MD5";
  case DigestAlgorithm::SHA1:
    return "SHA1";
  case DigestAlgorithm::SHA256:
    return "SHA256";
  case DigestAlgorithm::SHA512:
    return "SHA512";
  }
  return nullptr;
}

/** The fewest allocations per digest the TLS library allows: one context, fetched digest, re-initialized each time.

    @param[in] algorithm The digest to measure.
    @return Allocations per digest once warm.
 */
double
digest_floor(DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
  EVP_MD_CTX                              *ctx = EVP_MD_CTX_new();
#if TS_DIGEST_ALLOC_PROVIDERS
  EVP_MD *md = EVP_MD_fetch(nullptr, digest_name(algorithm), nullptr);
#else
  EVP_MD const *md = EVP_get_digestbyname(digest_name(algorithm));
#endif
  REQUIRE(ctx != nullptr);
  REQUIRE(md != nullptr);

  double const result = allocations_per_operation([&] {
#if TS_DIGEST_ALLOC_PROVIDERS
    EVP_DigestInit_ex2(ctx, md, nullptr);
#else
    EVP_DigestInit_ex(ctx, md, nullptr);
#endif
    EVP_DigestUpdate(ctx, MESSAGE.data(), MESSAGE.size());
    EVP_DigestFinal_ex(ctx, out.data(), nullptr);
  });

  EVP_MD_CTX_free(ctx);
#if TS_DIGEST_ALLOC_PROVIDERS
  EVP_MD_free(md);
#endif
  return result;
}

/** Allocations per digest with a new context for every call.

    @param[in] algorithm The digest to measure.
    @return Allocations per digest once warm.
 */
double
digest_per_call(DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
  EVP_MD const                            *md = EVP_get_digestbyname(digest_name(algorithm));

  REQUIRE(md != nullptr);
  return allocations_per_operation([&] {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, md, nullptr);
    EVP_DigestUpdate(ctx, MESSAGE.data(), MESSAGE.size());
    EVP_DigestFinal_ex(ctx, out.data(), nullptr);
    EVP_MD_CTX_free(ctx);
  });
}

/** The fewest allocations the TLS library allows for an HMAC-SHA256 under each of two alternating keys, from one
    long-lived context whose key is cleared after each HMAC.

    @return Allocations per pair of HMACs once warm.
 */
double
hmac_floor()
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
#if TS_DIGEST_ALLOC_PROVIDERS
  EVP_MAC     *mac = EVP_MAC_fetch(nullptr, OSSL_MAC_NAME_HMAC, nullptr);
  EVP_MAC_CTX *ctx = mac != nullptr ? EVP_MAC_CTX_new(mac) : nullptr;
  REQUIRE(ctx != nullptr);

  OSSL_PARAM params[] = {
    OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char *>("SHA256"), 0),
    OSSL_PARAM_construct_end(),
  };
  REQUIRE(EVP_MAC_CTX_set_params(ctx, params) == 1);

  auto one = [&](std::string_view key) {
    size_t length = 0;
    EVP_MAC_init(ctx, reinterpret_cast<unsigned char const *>(key.data()), key.size(), nullptr);
    EVP_MAC_update(ctx, reinterpret_cast<unsigned char const *>(MESSAGE.data()), MESSAGE.size());
    EVP_MAC_final(ctx, out.data(), &length, out.size());
    EVP_MAC_init(ctx, reinterpret_cast<unsigned char const *>(""), 0, nullptr);
  };
  double const result = allocations_per_operation([&] {
    one(KEY);
    one(OTHER_KEY);
  });

  EVP_MAC_CTX_free(ctx);
  EVP_MAC_free(mac);
#else
  HMAC_CTX *ctx = HMAC_CTX_new();
  REQUIRE(ctx != nullptr);

  auto one = [&](std::string_view key) {
    unsigned int length = 0;
    HMAC_Init_ex(ctx, key.data(), static_cast<int>(key.size()), EVP_sha256(), nullptr);
    HMAC_Update(ctx, reinterpret_cast<unsigned char const *>(MESSAGE.data()), MESSAGE.size());
    HMAC_Final(ctx, out.data(), &length);
    HMAC_Init_ex(ctx, "", 0, nullptr, nullptr);
  };
  double const result = allocations_per_operation([&] {
    one(KEY);
    one(OTHER_KEY);
  });

  HMAC_CTX_free(ctx);
#endif
  return result;
}

/** Allocations for an HMAC-SHA256 under each of two keys with the one-shot HMAC().

    @return Allocations per pair of HMACs once warm.
 */
double
hmac_per_call()
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  auto one = [&](std::string_view key) {
    unsigned int length = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<unsigned char const *>(MESSAGE.data()),
         MESSAGE.size(), out.data(), &length);
  };
  return allocations_per_operation([&] {
    one(KEY);
    one(OTHER_KEY);
  });
}

} // namespace

TEST_CASE("Digest allocates no more than the TLS library's reuse floor", "[Digest][alloc]")
{
  if (!hooks_installed) {
    SKIP("the TLS library has no allocator hooks, or they could not be installed");
  }

  for (auto algorithm : ALGORITHMS) {
    INFO("algorithm " << digest_name(algorithm));
    std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
    double const                             floor    = digest_floor(algorithm);
    double const                             per_call = digest_per_call(algorithm);
    INFO("floor " << floor << ", per call " << per_call);

    double const single = allocations_per_operation([&] { Digest::hash(algorithm, MESSAGE.data(), MESSAGE.size(), out.data()); });
    CHECK(single <= floor);
    CHECK(single < per_call);

    // Nested digests, as when one hash is computed while another is in progress, need two contexts.
    double const nested = allocations_per_operation([&] {
      Digest outer{algorithm};
      outer.update(MESSAGE.data(), MESSAGE.size());
      Digest::hash(algorithm, MESSAGE.data(), MESSAGE.size(), out.data());
      outer.finalize(out.data());
    });
    CHECK(nested <= 2 * floor);
    CHECK(nested < 2 * per_call);
  }
}

TEST_CASE("Hmac allocates no more than the TLS library's reuse floor", "[Hmac][alloc]")
{
  if (!hooks_installed) {
    SKIP("the TLS library has no allocator hooks, or they could not be installed");
  }
#if TS_DIGEST_ALLOC_PROVIDERS
  if (OpenSSL_version_num() < 0x30000030L) {
    SKIP("OpenSSL before 3.0.3 leaks keys in reused HMAC contexts, so Hmac does not pool them");
  }
#endif

  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
  double const                             floor    = hmac_floor();
  double const                             per_call = hmac_per_call();
  INFO("floor " << floor << ", per call " << per_call);

  double const pair = allocations_per_operation([&] {
    Hmac::hash(DigestAlgorithm::SHA256, KEY.data(), KEY.size(), MESSAGE.data(), MESSAGE.size(), out.data());
    Hmac::hash(DigestAlgorithm::SHA256, OTHER_KEY.data(), OTHER_KEY.size(), MESSAGE.data(), MESSAGE.size(), out.data());
  });
  CHECK(pair <= floor);
  CHECK(pair < per_call);
}

int
main(int argc, char *argv[])
{
#if TS_DIGEST_ALLOC_HOOKS
  // Must precede any allocation by the TLS library, including the one Catch2 setup might trigger.
  hooks_installed = CRYPTO_set_mem_functions(counting_malloc, counting_realloc, counting_free) == 1;
#endif
  return Catch::Session().run(argc, argv);
}
