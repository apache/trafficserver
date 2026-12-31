/** @file

  Unit tests for the split RAM cache, and for use of the RAM caches by several threads.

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

#include "main.h"
#include "test_doubles.h"

#include "../P_CacheInternal.h"
#include "../P_RamCache.h"
#include "../RamCacheCLFUS.h"

#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

constexpr int64_t MB = 1024 * 1024;

/// Records what is asked of it.
struct FakePart : public RamCache {
  int64_t                      max_bytes = 0;
  std::map<uint64_t, uint64_t> keys; ///< The aux key for each key.

  static std::vector<FakePart *> made; ///< The parts of the cache under test, which owns them.

  static RamCache *
  make()
  {
    return made.emplace_back(new FakePart);
  }

  void
  init(int64_t bytes, StripeSM *) override
  {
    max_bytes = bytes;
  }

  int
  get(CryptoHash *key, Ptr<IOBufferData> *, uint64_t auxkey) override
  {
    auto const spot = keys.find(key->u64[0]);
    return spot != keys.end() && spot->second == auxkey;
  }

  int
  put(CryptoHash *key, IOBufferData *, uint32_t, bool, uint64_t auxkey) override
  {
    keys[key->u64[0]] = auxkey;
    return 1;
  }

  int
  fixup(const CryptoHash *key, uint64_t old_auxkey, uint64_t new_auxkey) override
  {
    auto const spot = keys.find(key->u64[0]);
    if (spot == keys.end() || spot->second != old_auxkey) {
      return 0;
    }
    spot->second = new_auxkey;
    return 1;
  }

  int64_t
  size() const override
  {
    return keys.size();
  }
};

std::vector<FakePart *> FakePart::made;

CryptoHash
key_for(uint64_t n)
{
  std::mt19937_64 random{n};
  CryptoHash      key;
  key.u64[0] = random();
  key.u64[1] = random();
  return key;
}

/// Keeps every cache until the end, as a stripe does. The caches do not all free their entries.
RamCache *
keep(RamCache *cache)
{
  static std::vector<RamCache *> &all = *new std::vector<RamCache *>;
  return all.emplace_back(cache);
}

/// A stripe with the metrics that the RAM caches use.
struct TestStripe {
  CacheVol  vol;
  CacheDisk disk;
  StripeSM  sm{prepared(disk), 10, 0};

  TestStripe()
  {
    sm.cache_vol = &vol;
    for (CacheStatsBlock *rsb : {&cache_rsb, &vol.vol_rsb}) {
      rsb->ram_cache_bytes               = ts::Metrics::Gauge::createPtr("unit_test.split.bytes");
      rsb->ram_cache_hits                = ts::Metrics::Counter::createPtr("unit_test.split.hits");
      rsb->ram_cache_misses              = ts::Metrics::Counter::createPtr("unit_test.split.misses");
      rsb->ram_cache_compress_failures   = ts::Metrics::Counter::createPtr("unit_test.split.compress_failures");
      rsb->ram_cache_decompress_failures = ts::Metrics::Counter::createPtr("unit_test.split.decompress_failures");
    }
  }

  static CacheDisk *
  prepared(CacheDisk &d)
  {
    init_disk(d);
    return &d;
  }
};

} // namespace

TEST_CASE("The space is divided between parts that are not too small", "[cache][ramcache][split]")
{
  struct SizeCase {
    char const *description;
    int64_t     max_bytes;
    size_t      parts;
  };
  auto const test = GENERATE(values<SizeCase>({
    {"no space",                         0,           1 },
    {"less than the least for one part", MB,          1 },
    {"just short of two parts",          64 * MB - 1, 1 },
    {"two parts",                        64 * MB,     2 },
    {"the most parts",                   512 * MB,    16},
    {"more space than that needs",       100000 * MB, 16},
  }));
  CAPTURE(test.description, test.max_bytes);

  FakePart::made.clear();
  std::unique_ptr<RamCache> cache{new_RamCacheSplit(FakePart::make)};
  cache->init(test.max_bytes, nullptr);
  REQUIRE(FakePart::made.size() == test.parts);
  for (FakePart const *part : FakePart::made) {
    CHECK(part->max_bytes == test.max_bytes / static_cast<int64_t>(test.parts));
  }
}

TEST_CASE("Each key always goes to the same part", "[cache][ramcache][split]")
{
  constexpr uint64_t KEYS = 16000;

  FakePart::made.clear();
  std::unique_ptr<RamCache> cache{new_RamCacheSplit(FakePart::make)};
  cache->init(1024 * MB, nullptr);
  REQUIRE(FakePart::made.size() == 16);

  int wrong = 0;
  for (uint64_t n = 0; n < KEYS; ++n) {
    CryptoHash key  = key_for(n);
    wrong          += cache->put(&key, nullptr, 0, false, n) != 1;
  }
  for (uint64_t n = 0; n < KEYS; ++n) {
    CryptoHash        key = key_for(n);
    Ptr<IOBufferData> data;
    wrong += cache->get(&key, &data, n) != 1;
    wrong += cache->fixup(&key, n, n + KEYS) != 1;
    wrong += cache->get(&key, &data, n) != 0;
    wrong += cache->get(&key, &data, n + KEYS) != 1;
  }
  CHECK(wrong == 0);
  CHECK(cache->size() == KEYS);
  for (FakePart const *part : FakePart::made) {
    CHECK(part->size() > static_cast<int64_t>(KEYS / 16 * 8 / 10));
    CHECK(part->size() < static_cast<int64_t>(KEYS / 16 * 12 / 10));
  }
}

TEST_CASE("Without init, as for a volume with no RAM cache, nothing is kept", "[cache][ramcache][split]")
{
  FakePart::made.clear();
  std::unique_ptr<RamCache> cache{new_RamCacheSplit(FakePart::make)};
  CryptoHash                key = key_for(1);
  Ptr<IOBufferData>         data;
  CHECK(cache->put(&key, nullptr, 0, false, 0) == 0);
  CHECK(cache->get(&key, &data, 0) == 0);
  CHECK(cache->fixup(&key, 0, 1) == 0);
  CHECK(cache->size() == 0);
  CHECK(FakePart::made.empty());
}

// The threads share few enough keys, and the cache is small enough, that objects are found, replaced and pushed out all the
// time. What a thread finds has to be the object it asked for, in full.
TEST_CASE("Threads can use a RAM cache without the stripe lock", "[cache][ramcache][split]")
{
  struct ThreadCase {
    char const *description;
    RamCache *(*make)();
    bool is_copied;     ///< Whether the cache and its callers have their own copies.
    bool is_compressed; ///< Whether another thread compresses the objects meanwhile.
  };
  constexpr bool IS_COPIED = true, IS_SHARED = false, IS_COMPRESSED = true, IS_PLAIN = false;
  auto const     test = GENERATE(values<ThreadCase>({
    {"LRU",                       new_RamCacheLRU,    IS_SHARED, IS_PLAIN     },
    {"LRU, copied",               new_RamCacheLRU,    IS_COPIED, IS_PLAIN     },
    {"S3-FIFO",                   new_RamCacheS3FIFO, IS_SHARED, IS_PLAIN     },
    {"S3-FIFO, copied",           new_RamCacheS3FIFO, IS_COPIED, IS_PLAIN     },
    {"CLFUS",                     new_RamCacheCLFUS,  IS_SHARED, IS_PLAIN     },
    {"CLFUS, copied",             new_RamCacheCLFUS,  IS_COPIED, IS_PLAIN     },
    {"CLFUS, compressed",         new_RamCacheCLFUS,  IS_SHARED, IS_COMPRESSED},
    {"CLFUS, copied, compressed", new_RamCacheCLFUS,  IS_COPIED, IS_COMPRESSED},
  }));
  CAPTURE(test.description);

  constexpr int      THREADS   = 4;
  constexpr uint64_t KEYS      = 200;
  constexpr int64_t  MAX_BYTES = KEYS * 8192 / 2;
  constexpr auto     DURATION  = std::chrono::milliseconds(700);

  static TestStripe stripe;
  // Off for init(), so that only this test's own thread compresses.
  cache_config_ram_cache_compress        = CACHE_COMPRESSION_NONE;
  cache_config_ram_cache_use_seen_filter = 0;
  RamCache *cache                        = keep(test.make());
  cache->init(MAX_BYTES, &stripe.sm);
  cache_config_ram_cache_compress = test.is_compressed ? CACHE_COMPRESSION_FASTLZ : CACHE_COMPRESSION_NONE;

  int64_t const     failures = ts::Metrics::Counter::load(cache_rsb.ram_cache_decompress_failures);
  std::atomic<bool> is_done{false};
  std::atomic<int>  hits{0}, wrong{0}, compressed{0}, size_checks{0};

  auto length_of = [](uint64_t n) -> uint32_t { return 2000 + n * 30; };
  auto byte_at   = [](uint64_t n, uint32_t i) -> char { return static_cast<char>(n + i / 64); };

  std::vector<std::thread> threads;
  auto                     start = [&](auto body) {
    threads.emplace_back([&is_done, body]() mutable {
      EThread *self = new EThread();
      self->set_specific();
      while (!is_done.load(std::memory_order_relaxed)) {
        body();
      }
      delete self;
    });
  };
  for (int t = 0; t < THREADS; ++t) {
    start([&, random = std::mt19937(t)]() mutable {
      uint64_t const    n      = random() % KEYS;
      uint32_t const    len    = length_of(n);
      uint64_t const    auxkey = random() % 8 == 0;
      CryptoHash        key    = key_for(n);
      Ptr<IOBufferData> data;
      if (int const state = cache->get(&key, &data, auxkey); state) {
        ++hits;
        compressed   += state > RAM_HIT_COMPRESS_NONE;
        int is_wrong  = 0;
        for (uint32_t i = 0; i < len; ++i) {
          is_wrong |= data->data()[i] != byte_at(n, i);
        }
        wrong += is_wrong;
        if (test.is_copied) {
          memset(data->data(), 0xee, len); // it is this thread's own
        }
      } else {
        data = new_IOBufferData(iobuffer_size_to_index(len, MAX_BUFFER_SIZE_INDEX), MEMALIGNED);
        for (uint32_t i = 0; i < len; ++i) {
          data->data()[i] = byte_at(n, i);
        }
        cache->put(&key, data.get(), len, test.is_copied, auxkey);
        if (test.is_copied) {
          memset(data->data(), 0xee, len);
        }
      }
      if (random() % 16 == 0) {
        cache->fixup(&key, auxkey, !auxkey);
      }
    });
  }
  start([&] {
    if (test.is_compressed) {
      static_cast<RamCacheCLFUS *>(cache)->compress_entries(this_ethread());
    }
    // An entry's own size is included, so this can be somewhat more than the limit.
    wrong += cache->size() > MAX_BYTES * 3 / 2;
    ++size_checks;
  });
  std::this_thread::sleep_for(DURATION);
  is_done = true;
  for (auto &t : threads) {
    t.join();
  }
  cache_config_ram_cache_compress = CACHE_COMPRESSION_NONE;

  CHECK(wrong == 0);
  CHECK(hits > 100);
  CHECK(size_checks > 0);
  CHECK((compressed > 0) == test.is_compressed);
  CHECK(ts::Metrics::Counter::load(cache_rsb.ram_cache_decompress_failures) == failures);
}
