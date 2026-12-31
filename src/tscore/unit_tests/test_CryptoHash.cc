/**
  @file Test for CryptoHash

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

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "tscore/ink_assert.h"
#include "tscore/ink_defs.h"
#include "tscore/CryptoHash.h"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("CryptoHash", "[libts][CryptoHash]")
{
  CryptoHash        hash;
  ts::CryptoContext ctx;
  std::string_view  test   = "asdfsfsdfljhasdfkjasdkfuy239874kasjdf";
  std::string_view  sha256 = "2602CBA2CC0331EB7C455E9F36030B32CE9BB432A90759075F5A702772BE123B";
  std::string_view  md5    = "480AEF8C24AA94B80DC6214ECEC8CD1A";

  // Hash the test data
  ctx.update(test.data(), test.size());
  ctx.finalize(hash);

  // Write the output to a string
  char buffer[(CRYPTO_HASH_SIZE * 2) + 1];
  hash.toHexStr(buffer);

  // Compair to a known hash value
  if (CryptoContext::Setting == CryptoContext::SHA256) {
    REQUIRE(strlen(buffer) == sha256.size());
    if (strlen(buffer) == sha256.size()) {
      REQUIRE(memcmp(sha256.data(), buffer, sha256.size()) == 0);
    }
  } else {
    REQUIRE(strlen(buffer) == md5.size());
    REQUIRE(memcmp(md5.data(), buffer, md5.size()) == 0);
  }
}

namespace
{
struct crypto_vector {
  std::string_view message;
  std::string_view md5;
  std::string_view sha256;
};

constexpr std::array<crypto_vector, 3> CRYPTO_VECTORS = {
  {
   {"", "D41D8CD98F00B204E9800998ECF8427E", "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855"},
   {"abc", "900150983CD24FB0D6963F7D28E17F72", "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"},
   {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "8215EF0796A20BCAAAE116D3876C664A",
     "248D6A61D20638B8E5C026930C3E6039A33CE45964FF2167F6ECEDD419DB06C1"},
   }
};

std::string_view
expected_for(crypto_vector const &v)
{
  return CryptoContext::Setting == CryptoContext::SHA256 ? v.sha256 : v.md5;
}

std::string
hex(CryptoHash const &hash)
{
  char buffer[CRYPTO_HEX_SIZE];
  return hash.toHexStr(buffer);
}

std::string
hash_hex(std::string_view message)
{
  CryptoHash hash;
  CryptoContext().hash_immediate(hash, message.data(), static_cast<int>(message.size()));
  return hex(hash);
}
} // namespace

// Each context owns a pooled hash state; a copy would hand the same state back to the pool twice.
static_assert(!std::is_copy_constructible_v<CryptoContext>);
static_assert(!std::is_copy_assignable_v<CryptoContext>);

TEST_CASE("CryptoContext computes the standard test vectors", "[libts][CryptoHash]")
{
  for (auto const &v : CRYPTO_VECTORS) {
    INFO("message \"" << v.message << "\"");
    CHECK(hash_hex(v.message) == expected_for(v));

    // Fed in two pieces at every split point, as the cache key code does with URL components.
    for (size_t split = 0; split <= v.message.size(); ++split) {
      CryptoContext ctx;
      CryptoHash    hash;
      REQUIRE(ctx.update(v.message.data(), static_cast<int>(split)));
      REQUIRE(ctx.update(v.message.data() + split, static_cast<int>(v.message.size() - split)));
      REQUIRE(ctx.finalize(hash));
      CHECK(hex(hash) == expected_for(v));
    }
  }
}

TEST_CASE("CryptoContext refuses more work once finalized", "[libts][CryptoHash]")
{
  CryptoContext ctx;
  CryptoHash    hash;

  REQUIRE(ctx.update("abc", 3));
  REQUIRE(ctx.finalize(hash));
  CHECK_FALSE(ctx.update("abc", 3));
  CHECK_FALSE(ctx.finalize(hash));
}

TEST_CASE("CryptoContext hashes a million bytes", "[libts][CryptoHash]")
{
  std::string const million(1000000, 'a');
  std::string_view  expected = CryptoContext::Setting == CryptoContext::SHA256 ?
                                 "CDC76E5C9914FB9281A1C7E284D73E67F1809A48A497200E046D39CCC7112CD0" :
                                 "7707D6AE4E027C70EEA2A935C2296F21";

  CHECK(hash_hex(million) == expected);
}

TEST_CASE("CryptoContexts alive at once are independent", "[libts][CryptoHash]")
{
  // A cache lookup can compute one key while another is in progress, so contexts nest on a thread.
  std::vector<std::unique_ptr<CryptoContext>> contexts;
  for (size_t i = 0; i < 20; ++i) {
    contexts.push_back(std::make_unique<CryptoContext>());
  }
  for (size_t i = 0; i < contexts.size(); ++i) {
    auto const &v = CRYPTO_VECTORS[i % CRYPTO_VECTORS.size()];
    REQUIRE(contexts[i]->update(v.message.data(), static_cast<int>(v.message.size())));
  }
  for (size_t i = contexts.size(); i-- > 0;) {
    CryptoHash hash;
    REQUIRE(contexts[i]->finalize(hash));
    CHECK(hex(hash) == expected_for(CRYPTO_VECTORS[i % CRYPTO_VECTORS.size()]));
  }

  // Contexts destroyed part way through must not affect later ones.
  for (size_t i = 0; i < 20; ++i) {
    CryptoContext abandoned;
    abandoned.update("leftover", 8);
  }
  CHECK(hash_hex("abc") == expected_for(CRYPTO_VECTORS[1]));
}

TEST_CASE("CryptoContext is correct when many threads hash concurrently", "[libts][CryptoHash]")
{
  std::vector<std::string> messages;
  std::vector<std::string> expected;
  for (size_t i = 0; i < 64; ++i) {
    messages.push_back(std::string(i * 29 % 700, static_cast<char>('a' + i % 26)));
    expected.push_back(hash_hex(messages.back()));
  }

  std::atomic<int>         mismatches{0};
  std::vector<std::thread> threads;
  for (size_t t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (size_t round = 0; round < 100; ++round) {
        for (size_t i = 0; i < messages.size(); ++i) {
          size_t const n = (i + t) % messages.size();
          CryptoHash   hash;
          CryptoContext().hash_immediate(hash, messages[n].data(), static_cast<int>(messages[n].size()));
          char buffer[CRYPTO_HEX_SIZE];
          if (expected[n] != hash.toHexStr(buffer)) {
            mismatches.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  CHECK(mismatches.load() == 0);
}
