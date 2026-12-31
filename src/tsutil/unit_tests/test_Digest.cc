/** @file

  Unit tests for ts::Digest and ts::Hmac.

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
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tsutil/Digest.h"

using ts::Digest;
using ts::DigestAlgorithm;
using ts::Hmac;

namespace
{
constexpr std::array<DigestAlgorithm, ts::DIGEST_ALGORITHM_COUNT> ALL_ALGORITHMS = {
  DigestAlgorithm::MD5, DigestAlgorithm::SHA1, DigestAlgorithm::SHA256, DigestAlgorithm::SHA512};

std::string
to_hex(uint8_t const *bytes, size_t length)
{
  static constexpr char DIGITS[] = "0123456789abcdef";
  std::string           hex;

  for (size_t i = 0; i < length; ++i) {
    hex += DIGITS[bytes[i] >> 4];
    hex += DIGITS[bytes[i] & 0xf];
  }
  return hex;
}

// Catch2 assertions are not thread safe, so threads use these, which report failure as an empty string.
std::string
digest_hex_unchecked(DigestAlgorithm algorithm, std::string_view data)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  if (!Digest::hash(algorithm, data.data(), data.size(), out.data())) {
    return {};
  }
  return to_hex(out.data(), ts::digest_size(algorithm));
}

std::string
hmac_hex_unchecked(DigestAlgorithm algorithm, std::string_view key, std::string_view data)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  if (!Hmac::hash(algorithm, key.data(), key.size(), data.data(), data.size(), out.data())) {
    return {};
  }
  return to_hex(out.data(), ts::digest_size(algorithm));
}

std::string
digest_hex(DigestAlgorithm algorithm, std::string_view data)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(Digest::hash(algorithm, data.data(), data.size(), out.data()));
  return to_hex(out.data(), ts::digest_size(algorithm));
}

std::string
finalize_hex(Digest &digest, DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(digest.finalize(out.data()));
  return to_hex(out.data(), ts::digest_size(algorithm));
}

std::string
hmac_hex(DigestAlgorithm algorithm, std::string_view key, std::string_view data)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(Hmac::hash(algorithm, key.data(), key.size(), data.data(), data.size(), out.data()));
  return to_hex(out.data(), ts::digest_size(algorithm));
}

std::string
finalize_hex(Hmac &hmac, DigestAlgorithm algorithm)
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(hmac.finalize(out.data()));
  return to_hex(out.data(), ts::digest_size(algorithm));
}

constexpr std::string_view TWO_BLOCK_MESSAGE = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";

struct digest_vector {
  DigestAlgorithm  algorithm;
  std::string_view message;
  std::string_view expected;
};

// FIPS 180 / RFC 1321 messages.
constexpr std::array<digest_vector, 12> DIGEST_VECTORS = {
  {
   {DigestAlgorithm::MD5, "", "d41d8cd98f00b204e9800998ecf8427e"},
   {DigestAlgorithm::MD5, "abc", "900150983cd24fb0d6963f7d28e17f72"},
   {DigestAlgorithm::MD5, TWO_BLOCK_MESSAGE, "8215ef0796a20bcaaae116d3876c664a"},
   {DigestAlgorithm::SHA1, "", "da39a3ee5e6b4b0d3255bfef95601890afd80709"},
   {DigestAlgorithm::SHA1, "abc", "a9993e364706816aba3e25717850c26c9cd0d89d"},
   {DigestAlgorithm::SHA1, TWO_BLOCK_MESSAGE, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"},
   {DigestAlgorithm::SHA256, "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
   {DigestAlgorithm::SHA256, "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
   {DigestAlgorithm::SHA256, TWO_BLOCK_MESSAGE, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
   {DigestAlgorithm::SHA512, "",
     "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927d"
     "a3e"},
   {DigestAlgorithm::SHA512, "abc",
     "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca"
     "49f"},
   {DigestAlgorithm::SHA512, TWO_BLOCK_MESSAGE,
     "204a8fc6dda82f0a0ced7beb8e08a41657c16ef468b228a8279be331a703c33596fd15c13b1b07f9aa1d3bea57789ca031ad85c7a71dd70354ec631238ca3"
     "445"},
   }
};

struct million_a_vector {
  DigestAlgorithm  algorithm;
  std::string_view expected;
};

constexpr std::array<million_a_vector, 4> MILLION_A_VECTORS = {
  {
   {DigestAlgorithm::MD5, "7707d6ae4e027c70eea2a935c2296f21"},
   {DigestAlgorithm::SHA1, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"},
   {DigestAlgorithm::SHA256, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"},
   {DigestAlgorithm::SHA512, "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973ebde0ff244877ea60a4cb0432ce577c31beb00"
                              "9c5c2c49aa2e4eadb217ad8cc09b"},
   }
};

std::string const RFC4231_KEY_1(20, '\x0b');
std::string const LONG_KEY(131, '\xaa');

constexpr std::string_view HI_THERE      = "Hi There";
constexpr std::string_view JEFE          = "Jefe";
constexpr std::string_view WHAT_DO_YA    = "what do ya want for nothing?";
constexpr std::string_view LONG_KEY_DATA = "Test Using Larger Than Block-Size Key - Hash Key First";
constexpr std::string_view SHA256_HI     = "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7";
constexpr std::string_view SHA256_JEFE   = "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843";
constexpr std::string_view SHA256_LONG   = "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54";
constexpr std::string_view SHA256_EMPTY  = "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad";
constexpr std::string_view MD5_JEFE      = "750c783e6ab0b503eaa86e310a5db738";
constexpr std::string_view SHA1_HI       = "b617318655057264e28bc0b6fb378c8ef146be00";
constexpr std::string_view SHA1_JEFE     = "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79";
constexpr std::string_view SHA512_JEFE = "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65f"
                                         "8f0e6fdcaeab1a34d4a6b4b636e070a38bce737";
constexpr std::string_view SHA512_LONG = "80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f3526b56d037e05f2598bd0fd2215"
                                         "d6a1e5295e64f73f63f0aec8b915a985d786598";
constexpr std::string_view MD5_EMPTY_KEY  = "74e6f7298a9c2d168935f58c001bad88";
constexpr std::string_view SHA1_EMPTY_KEY = "fbdb1d1b18aa6c08324b7d64b71fb76370690e1d";

/** A deterministic set of messages of assorted lengths, and their digests computed one at a time.

    Threaded tests hash these concurrently and compare against the reference, so any cross-talk between pooled
    contexts shows up as a wrong digest.
 */
struct reference_set {
  std::vector<std::string> messages;
  std::vector<std::string> digests;

  explicit reference_set(DigestAlgorithm algorithm)
  {
    for (size_t i = 0; i < 64; ++i) {
      std::string message;
      for (size_t j = 0; j < i * 37 % 1500; ++j) {
        message += static_cast<char>((i * 131 + j * 7) & 0xff);
      }
      digests.push_back(digest_hex(algorithm, message));
      messages.push_back(std::move(message));
    }
  }
};

} // namespace

TEST_CASE("Digest computes the standard test vectors", "[Digest]")
{
  for (auto const &v : DIGEST_VECTORS) {
    INFO("algorithm " << static_cast<int>(v.algorithm) << " message \"" << v.message << "\"");
    CHECK(digest_hex(v.algorithm, v.message) == v.expected);
  }
}

TEST_CASE("Digest gives the same result however the input is split", "[Digest]")
{
  for (auto const &v : DIGEST_VECTORS) {
    INFO("algorithm " << static_cast<int>(v.algorithm) << " message \"" << v.message << "\"");

    SECTION("one byte at a time")
    {
      Digest digest{v.algorithm};
      for (char c : v.message) {
        REQUIRE(digest.update(&c, 1));
      }
      CHECK(finalize_hex(digest, v.algorithm) == v.expected);
    }

    SECTION("split at every offset")
    {
      for (size_t split = 0; split <= v.message.size(); ++split) {
        Digest digest{v.algorithm};
        REQUIRE(digest.update(v.message.data(), split));
        REQUIRE(digest.update(v.message.data() + split, v.message.size() - split));
        CHECK(finalize_hex(digest, v.algorithm) == v.expected);
      }
    }

    SECTION("empty and null updates are no-ops")
    {
      Digest digest{v.algorithm};
      REQUIRE(digest.update(nullptr, 0));
      REQUIRE(digest.update(v.message.data(), v.message.size()));
      REQUIRE(digest.update("", 0));
      CHECK(finalize_hex(digest, v.algorithm) == v.expected);
    }
  }
}

TEST_CASE("Digest handles a million bytes fed in uneven chunks", "[Digest]")
{
  std::string const million(1000000, 'a');

  for (auto const &v : MILLION_A_VECTORS) {
    INFO("algorithm " << static_cast<int>(v.algorithm));
    CHECK(digest_hex(v.algorithm, million) == v.expected);

    Digest digest{v.algorithm};
    size_t offset = 0;
    for (size_t chunk = 1; offset < million.size(); chunk = chunk * 3 % 997 + 1) {
      size_t const n = std::min(chunk, million.size() - offset);
      REQUIRE(digest.update(million.data() + offset, n));
      offset += n;
    }
    CHECK(finalize_hex(digest, v.algorithm) == v.expected);
  }
}

TEST_CASE("Digest is finished once finalized", "[Digest]")
{
  Digest                                   digest{DigestAlgorithm::SHA256};
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(digest.is_valid());
  REQUIRE(digest.update("abc", 3));
  REQUIRE(digest.finalize(out.data()));
  CHECK_FALSE(digest.is_valid());
  CHECK_FALSE(digest.update("abc", 3));
  CHECK_FALSE(digest.finalize(out.data()));
}

TEST_CASE("Digests alive at once on one thread are independent", "[Digest]")
{
  for (auto algorithm : ALL_ALGORITHMS) {
    INFO("algorithm " << static_cast<int>(algorithm));
    std::string const expected_abc = digest_hex(algorithm, "abc");
    std::string const expected_two = digest_hex(algorithm, TWO_BLOCK_MESSAGE);

    // More live digests than a thread caches, interleaving updates so any shared state would corrupt a result.
    std::vector<std::unique_ptr<Digest>> digests;
    for (size_t i = 0; i < 20; ++i) {
      digests.push_back(std::make_unique<Digest>(algorithm));
    }
    for (size_t i = 0; i < digests.size(); ++i) {
      std::string_view const message = i % 2 ? std::string_view{"abc"} : TWO_BLOCK_MESSAGE;
      REQUIRE(digests[i]->update(message.data(), message.size() / 2));
    }
    for (size_t i = 0; i < digests.size(); ++i) {
      std::string_view const message = i % 2 ? std::string_view{"abc"} : TWO_BLOCK_MESSAGE;
      REQUIRE(digests[i]->update(message.data() + message.size() / 2, message.size() - message.size() / 2));
    }
    // Finalize in reverse so contexts go back to the cache in a different order than they came out.
    for (size_t i = digests.size(); i-- > 0;) {
      CHECK(finalize_hex(*digests[i], algorithm) == (i % 2 ? expected_abc : expected_two));
    }
  }
}

TEST_CASE("Digest is not affected by earlier abandoned digests", "[Digest]")
{
  for (auto algorithm : ALL_ALGORITHMS) {
    INFO("algorithm " << static_cast<int>(algorithm));
    // Abandon digests part way through, which returns contexts holding partial state to the cache.
    for (size_t i = 0; i < 20; ++i) {
      Digest abandoned{algorithm};
      REQUIRE(abandoned.update("partial input that must not leak", 32));
    }
    for (auto const &v : DIGEST_VECTORS) {
      if (v.algorithm == algorithm) {
        CHECK(digest_hex(algorithm, v.message) == v.expected);
      }
    }
  }
}

TEST_CASE("Digest interleaves algorithms on one thread", "[Digest]")
{
  for (size_t round = 0; round < 4; ++round) {
    for (auto const &v : DIGEST_VECTORS) {
      CHECK(digest_hex(v.algorithm, v.message) == v.expected);
    }
  }
}

TEST_CASE("Digest can be finished on a thread other than the one that started it", "[Digest]")
{
  auto digest = std::make_unique<Digest>(DigestAlgorithm::SHA256);
  REQUIRE(digest->update("ab", 2));

  std::string result;
  std::string after;
  std::thread other{[&] {
    std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
    if (digest->update("c", 1) && digest->finalize(out.data())) {
      result = to_hex(out.data(), 32);
    }
    digest.reset();
    // The context now sits in this thread's cache; it must still produce correct digests here.
    after = digest_hex_unchecked(DigestAlgorithm::SHA256, TWO_BLOCK_MESSAGE);
  }};
  other.join();

  CHECK(result == DIGEST_VECTORS[7].expected);
  CHECK(after == DIGEST_VECTORS[8].expected);
  CHECK(digest_hex(DigestAlgorithm::SHA256, "abc") == DIGEST_VECTORS[7].expected);
}

TEST_CASE("Digest is correct when many threads hash concurrently", "[Digest][threads]")
{
  for (auto algorithm : ALL_ALGORITHMS) {
    INFO("algorithm " << static_cast<int>(algorithm));
    reference_set const reference{algorithm};
    std::atomic<int>    mismatches{0};

    std::vector<std::thread> threads;
    for (size_t t = 0; t < 8; ++t) {
      threads.emplace_back([&, t] {
        for (size_t round = 0; round < 50; ++round) {
          for (size_t i = 0; i < reference.messages.size(); ++i) {
            size_t const       n       = (i + t + round) % reference.messages.size();
            std::string const &message = reference.messages[n];
            Digest             digest{algorithm};
            digest.update(message.data(), message.size() / 3);
            digest.update(message.data() + message.size() / 3, message.size() - message.size() / 3);
            std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
            if (!digest.finalize(out.data()) || to_hex(out.data(), ts::digest_size(algorithm)) != reference.digests[n]) {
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
}

TEST_CASE("Digest stays correct across an algorithm reload", "[Digest][reload]")
{
  std::string const expected = std::string{DIGEST_VECTORS[8].expected};

  SECTION("a digest started before the reload finishes correctly")
  {
    Digest digest{DigestAlgorithm::SHA256};
    REQUIRE(digest.update(TWO_BLOCK_MESSAGE.data(), 10));
    ts::digest_algorithms_reload();
    REQUIRE(digest.update(TWO_BLOCK_MESSAGE.data() + 10, TWO_BLOCK_MESSAGE.size() - 10));
    CHECK(finalize_hex(digest, DigestAlgorithm::SHA256) == expected);
    CHECK(digest_hex(DigestAlgorithm::SHA256, TWO_BLOCK_MESSAGE) == expected);
  }

  SECTION("reloads concurrent with hashing")
  {
    reference_set const reference{DigestAlgorithm::SHA256};
    std::atomic<bool>   done{false};
    std::atomic<int>    mismatches{0};

    std::vector<std::thread> threads;
    for (size_t t = 0; t < 4; ++t) {
      threads.emplace_back([&] {
        while (!done.load(std::memory_order_acquire)) {
          for (size_t i = 0; i < reference.messages.size(); ++i) {
            if (digest_hex_unchecked(DigestAlgorithm::SHA256, reference.messages[i]) != reference.digests[i]) {
              mismatches.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
      });
    }
    for (size_t i = 0; i < 20; ++i) {
      ts::digest_algorithms_reload();
      std::this_thread::yield();
    }
    done.store(true, std::memory_order_release);
    for (auto &thread : threads) {
      thread.join();
    }
    CHECK(mismatches.load() == 0);
  }
}

TEST_CASE("Hmac computes the standard test vectors", "[Hmac]")
{
  // RFC 2202 and RFC 4231 cases, plus empty keys, which take the "no key" path through the TLS library.
  CHECK(hmac_hex(DigestAlgorithm::SHA256, RFC4231_KEY_1, HI_THERE) == SHA256_HI);
  CHECK(hmac_hex(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE);
  CHECK(hmac_hex(DigestAlgorithm::SHA256, LONG_KEY, LONG_KEY_DATA) == SHA256_LONG);
  CHECK(hmac_hex(DigestAlgorithm::SHA256, "", "") == SHA256_EMPTY);
  CHECK(hmac_hex(DigestAlgorithm::MD5, JEFE, WHAT_DO_YA) == MD5_JEFE);
  CHECK(hmac_hex(DigestAlgorithm::MD5, "", "") == MD5_EMPTY_KEY);
  CHECK(hmac_hex(DigestAlgorithm::SHA1, RFC4231_KEY_1, HI_THERE) == SHA1_HI);
  CHECK(hmac_hex(DigestAlgorithm::SHA1, JEFE, WHAT_DO_YA) == SHA1_JEFE);
  CHECK(hmac_hex(DigestAlgorithm::SHA1, "", "") == SHA1_EMPTY_KEY);
  CHECK(hmac_hex(DigestAlgorithm::SHA512, JEFE, WHAT_DO_YA) == SHA512_JEFE);
  CHECK(hmac_hex(DigestAlgorithm::SHA512, LONG_KEY, LONG_KEY_DATA) == SHA512_LONG);
}

TEST_CASE("Hmac treats a null key as an empty key", "[Hmac]")
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  // Key the cached context first, so a null key that kept the previous key would be caught.
  CHECK(hmac_hex(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE);
  REQUIRE(Hmac::hash(DigestAlgorithm::SHA256, nullptr, 0, nullptr, 0, out.data()));
  CHECK(to_hex(out.data(), 32) == SHA256_EMPTY);
}

TEST_CASE("Hmac never reuses the key of an earlier HMAC", "[Hmac]")
{
  for (size_t round = 0; round < 5; ++round) {
    CHECK(hmac_hex(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE);
    CHECK(hmac_hex(DigestAlgorithm::SHA256, RFC4231_KEY_1, HI_THERE) == SHA256_HI);
    CHECK(hmac_hex(DigestAlgorithm::SHA256, LONG_KEY, LONG_KEY_DATA) == SHA256_LONG);
    CHECK(hmac_hex(DigestAlgorithm::SHA256, "", "") == SHA256_EMPTY);
  }

  // Abandoned HMACs return keyed contexts with partial input to the cache.
  for (size_t i = 0; i < 20; ++i) {
    Hmac abandoned{DigestAlgorithm::SHA256, LONG_KEY.data(), LONG_KEY.size()};
    REQUIRE(abandoned.update("partial", 7));
  }
  CHECK(hmac_hex(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE);
  CHECK(hmac_hex(DigestAlgorithm::SHA256, "", "") == SHA256_EMPTY);
}

TEST_CASE("Hmac gives the same result however the input is split", "[Hmac]")
{
  for (size_t split = 0; split <= WHAT_DO_YA.size(); ++split) {
    Hmac hmac{DigestAlgorithm::SHA256, JEFE.data(), JEFE.size()};
    REQUIRE(hmac.update(WHAT_DO_YA.data(), split));
    REQUIRE(hmac.update(WHAT_DO_YA.data() + split, WHAT_DO_YA.size() - split));
    CHECK(finalize_hex(hmac, DigestAlgorithm::SHA256) == SHA256_JEFE);
  }
}

TEST_CASE("Hmacs alive at once on one thread are independent", "[Hmac]")
{
  Hmac jefe{DigestAlgorithm::SHA256, JEFE.data(), JEFE.size()};
  Hmac hi{DigestAlgorithm::SHA256, RFC4231_KEY_1.data(), RFC4231_KEY_1.size()};
  Hmac jefe512{DigestAlgorithm::SHA512, JEFE.data(), JEFE.size()};

  REQUIRE(jefe.update(WHAT_DO_YA.data(), 5));
  REQUIRE(hi.update(HI_THERE.data(), 2));
  REQUIRE(jefe512.update(WHAT_DO_YA.data(), WHAT_DO_YA.size()));
  REQUIRE(jefe.update(WHAT_DO_YA.data() + 5, WHAT_DO_YA.size() - 5));
  REQUIRE(hi.update(HI_THERE.data() + 2, HI_THERE.size() - 2));

  CHECK(finalize_hex(hi, DigestAlgorithm::SHA256) == SHA256_HI);
  CHECK(finalize_hex(jefe512, DigestAlgorithm::SHA512) == SHA512_JEFE);
  CHECK(finalize_hex(jefe, DigestAlgorithm::SHA256) == SHA256_JEFE);
}

TEST_CASE("Hmac is finished once finalized", "[Hmac]")
{
  Hmac                                     hmac{DigestAlgorithm::SHA256, JEFE.data(), JEFE.size()};
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  REQUIRE(hmac.is_valid());
  REQUIRE(hmac.finalize(out.data()));
  CHECK_FALSE(hmac.is_valid());
  CHECK_FALSE(hmac.update("abc", 3));
  CHECK_FALSE(hmac.finalize(out.data()));
}

TEST_CASE("Hmac is correct when many threads use different keys concurrently", "[Hmac][threads]")
{
  std::atomic<int>         mismatches{0};
  std::vector<std::thread> threads;

  for (size_t t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (size_t i = 0; i < 2000; ++i) {
        bool ok = true;
        switch ((i + t) % 3) {
        case 0:
          ok = hmac_hex_unchecked(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE;
          break;
        case 1:
          ok = hmac_hex_unchecked(DigestAlgorithm::SHA256, RFC4231_KEY_1, HI_THERE) == SHA256_HI;
          break;
        default:
          ok = hmac_hex_unchecked(DigestAlgorithm::SHA1, JEFE, WHAT_DO_YA) == SHA1_JEFE;
          break;
        }
        if (!ok) {
          mismatches.fetch_add(1, std::memory_order_relaxed);
        }
      }
      if (t == 0) {
        ts::digest_algorithms_reload();
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  CHECK(mismatches.load() == 0);
  CHECK(hmac_hex(DigestAlgorithm::SHA256, JEFE, WHAT_DO_YA) == SHA256_JEFE);
}
