/** @file

  Checks ts::Digest and ts::Hmac when the process switches to the FIPS provider.

  Switching changes process-wide library state, so this test runs as its own executable. It is skipped where the
  TLS library has no providers or no FIPS provider is installed.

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

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include <openssl/opensslv.h>

#include "tsutil/Digest.h"

#if OPENSSL_VERSION_NUMBER >= 0x30000000L && !defined(OPENSSL_IS_BORINGSSL) && !defined(OPENSSL_IS_AWSLC)
#include <openssl/evp.h>
#include <openssl/provider.h>

using ts::Digest;
using ts::DigestAlgorithm;
using ts::Hmac;

namespace
{
// RFC 4231 test case 1. The key is long enough for the FIPS provider's minimum HMAC key length.
constexpr std::string_view KEY  = "\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b\x0b";
constexpr std::string_view DATA = "Hi There";

std::string
digest_hex(DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
  std::string                              hex;

  if (!Digest::hash(algorithm, "abc", 3, out.data())) {
    return "failed";
  }
  for (size_t i = 0; i < ts::digest_size(algorithm); ++i) {
    char byte[3];
    snprintf(byte, sizeof(byte), "%02x", out[i]);
    hex += byte;
  }
  return hex;
}

bool
hmac_works(DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  return Hmac::hash(algorithm, KEY.data(), KEY.size(), DATA.data(), DATA.size(), out.data());
}
} // namespace

TEST_CASE("Digest and Hmac follow a switch to the FIPS provider", "[Digest][Hmac][fips]")
{
  // Use every algorithm first, so the reload has handles and pooled contexts from the default provider to replace.
  std::string const md5    = digest_hex(DigestAlgorithm::MD5);
  std::string const sha256 = digest_hex(DigestAlgorithm::SHA256);
  REQUIRE(md5 == "900150983cd24fb0d6963f7d28e17f72");
  REQUIRE(sha256 == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  REQUIRE(hmac_works(DigestAlgorithm::MD5));
  REQUIRE(hmac_works(DigestAlgorithm::SHA256));

  // Loading a provider explicitly stops the default one from loading implicitly, so keep it loaded too.
  OSSL_PROVIDER *default_provider = OSSL_PROVIDER_load(nullptr, "default");
  OSSL_PROVIDER *fips_provider    = OSSL_PROVIDER_load(nullptr, "fips");
  if (fips_provider == nullptr) {
    OSSL_PROVIDER_unload(default_provider);
    SKIP("no FIPS provider is installed");
  }
  REQUIRE(EVP_set_default_properties(nullptr, "fips=yes") == 1);
  ts::digest_algorithms_reload();

  // FIPS supplies the SHA family. MD5 is not FIPS approved, but cache keys and other non-cryptographic uses of it must
  // keep working, so it comes from the default provider. An HMAC built on MD5 is refused, as with HMAC() itself.
  CHECK(digest_hex(DigestAlgorithm::SHA256) == sha256);
  CHECK(digest_hex(DigestAlgorithm::SHA1) == "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK(digest_hex(DigestAlgorithm::MD5) == md5);
  CHECK(hmac_works(DigestAlgorithm::SHA256));
  CHECK_FALSE(hmac_works(DigestAlgorithm::MD5));

  REQUIRE(EVP_set_default_properties(nullptr, "") == 1);
  ts::digest_algorithms_reload();
  CHECK(hmac_works(DigestAlgorithm::MD5));
  CHECK(digest_hex(DigestAlgorithm::MD5) == md5);

  OSSL_PROVIDER_unload(fips_provider);
  OSSL_PROVIDER_unload(default_provider);
}

TEST_CASE("Digest keeps MD5 when only the FIPS and base providers are loaded", "[Digest][Hmac][fips]")
{
  // Probe for the FIPS module while keeping the implicit default provider, so a skip leaves the process as it found
  // it. Loading the base provider explicitly, before any fetch, then keeps the default provider from loading.
  constexpr int  RETAIN_FALLBACKS = 1;
  OSSL_PROVIDER *fips_provider    = OSSL_PROVIDER_try_load(nullptr, "fips", RETAIN_FALLBACKS);
  if (fips_provider == nullptr) {
    SKIP("no FIPS provider is installed");
  }
  OSSL_PROVIDER *base_provider = OSSL_PROVIDER_load(nullptr, "base");
  REQUIRE(base_provider != nullptr);
  if (OSSL_PROVIDER_available(nullptr, "default") == 1) {
    OSSL_PROVIDER_unload(base_provider);
    OSSL_PROVIDER_unload(fips_provider);
    SKIP("the default provider is already loaded in this process; run this test case on its own");
  }
  ts::digest_algorithms_reload();

  // No loaded provider implements MD5, yet cache keys still need it.
  CHECK(digest_hex(DigestAlgorithm::MD5) == "900150983cd24fb0d6963f7d28e17f72");
  CHECK(digest_hex(DigestAlgorithm::SHA256) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hmac_works(DigestAlgorithm::SHA256));
  CHECK_FALSE(hmac_works(DigestAlgorithm::MD5));

  OSSL_PROVIDER_unload(base_provider);
  OSSL_PROVIDER_unload(fips_provider);
  // Unloading the explicit providers would leave the process with none, since the default provider never loads
  // implicitly once another was loaded. Keep it loaded for later test cases in the same process.
  REQUIRE(OSSL_PROVIDER_load(nullptr, "default") != nullptr);
  ts::digest_algorithms_reload();
}

#else

TEST_CASE("Digest and Hmac follow a switch to the FIPS provider", "[Digest][Hmac][fips]")
{
  SKIP("the TLS library has no providers");
}

TEST_CASE("Digest keeps MD5 when only the FIPS and base providers are loaded", "[Digest][Hmac][fips]")
{
  SKIP("the TLS library has no providers");
}

#endif
