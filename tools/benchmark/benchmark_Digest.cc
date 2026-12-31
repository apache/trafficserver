/** @file

  Benchmarks of ts::Digest, ts::Hmac and CryptoContext against a new EVP context per operation. For throughput as
  threads are added, run

      benchmark_Digest "[threads]"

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

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <thread>
#include <vector>

#define CATCH_CONFIG_ENABLE_BENCHMARKING
#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "tscore/CryptoHash.h"
#include "tsutil/Digest.h"

namespace
{
/// About the size of a cache key's URL.
constexpr std::string_view KEY = "http://www.example.com:80/some/path/to/object.jpg?query=value";
constexpr std::string_view SECRET{"benchmark secret"};

uint8_t
per_op_evp_sha256()
{
  std::array<uint8_t, EVP_MAX_MD_SIZE> out{};
  EVP_MD_CTX                          *ctx = EVP_MD_CTX_new();

  EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
  EVP_DigestUpdate(ctx, KEY.data(), KEY.size());
  EVP_DigestFinal_ex(ctx, out.data(), nullptr);
  EVP_MD_CTX_free(ctx);
  return out[0];
}

uint8_t
digest_sha256()
{
  std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};

  ts::Digest::hash(ts::DigestAlgorithm::SHA256, KEY.data(), KEY.size(), out.data());
  return out[0];
}

uint8_t
crypto_context()
{
  CryptoHash hash;

  CryptoContext().hash_immediate(hash, KEY.data(), static_cast<int>(KEY.size()));
  return hash.u8[0];
}

/// Hashes per second across @a threads threads, each running @a op @a iterations times.
template <typename F>
double
throughput(unsigned threads, int iterations, F op)
{
  std::vector<std::thread> workers;
  auto const               start = std::chrono::steady_clock::now();

  for (unsigned t = 0; t < threads; ++t) {
    workers.emplace_back([&] {
      unsigned sink = 0;
      for (int i = 0; i < iterations; ++i) {
        sink += op();
      }
      static_cast<void>(sink);
    });
  }
  for (auto &worker : workers) {
    worker.join();
  }
  std::chrono::duration<double> const elapsed = std::chrono::steady_clock::now() - start;
  return threads * static_cast<double>(iterations) / elapsed.count();
}
} // namespace

TEST_CASE("Digest", "[bench][digest]")
{
  BENCHMARK("SHA-256, per-op EVP")
  {
    return per_op_evp_sha256();
  };

  BENCHMARK("SHA-256, ts::Digest")
  {
    return digest_sha256();
  };

  BENCHMARK("SHA-1, per-op EVP_Digest")
  {
    std::array<uint8_t, EVP_MAX_MD_SIZE> out{};
    EVP_Digest(KEY.data(), KEY.size(), out.data(), nullptr, EVP_sha1(), nullptr);
    return out[0];
  };

  BENCHMARK("SHA-1, ts::Digest")
  {
    std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
    ts::Digest::hash(ts::DigestAlgorithm::SHA1, KEY.data(), KEY.size(), out.data());
    return out[0];
  };

  BENCHMARK("CryptoContext (cache key hash)")
  {
    return crypto_context();
  };
}

TEST_CASE("Hmac", "[bench][hmac]")
{
  BENCHMARK("HMAC-SHA256, HMAC()")
  {
    std::array<uint8_t, EVP_MAX_MD_SIZE> out{};
    unsigned int                         length = 0;
    HMAC(EVP_sha256(), SECRET.data(), SECRET.size(), reinterpret_cast<unsigned char const *>(KEY.data()), KEY.size(), out.data(),
         &length);
    return out[0];
  };

  BENCHMARK("HMAC-SHA256, ts::Hmac")
  {
    std::array<uint8_t, ts::DIGEST_MAX_SIZE> out{};
    ts::Hmac::hash(ts::DigestAlgorithm::SHA256, SECRET.data(), SECRET.size(), KEY.data(), KEY.size(), out.data());
    return out[0];
  };
}

TEST_CASE("Digest throughput by thread count", "[bench][threads]")
{
  constexpr int  ITERATIONS = 500000;
  unsigned const max        = std::max(1u, std::thread::hardware_concurrency());

  std::vector<unsigned> counts;
  for (unsigned threads = 1; threads < max; threads *= 2) {
    counts.push_back(threads);
  }
  counts.push_back(max);

  printf("%8s %22s %22s %22s\n", "threads", "per-op EVP SHA-256", "ts::Digest SHA-256", "CryptoContext");
  for (unsigned threads : counts) {
    printf("%8u %18.2f M/s %18.2f M/s %18.2f M/s\n", threads, throughput(threads, ITERATIONS, per_op_evp_sha256) / 1e6,
           throughput(threads, ITERATIONS, digest_sha256) / 1e6, throughput(threads, ITERATIONS, crypto_context) / 1e6);
  }
}
