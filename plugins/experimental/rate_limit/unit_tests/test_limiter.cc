/** @file

  Unit tests for the rate_limit plugin's BucketManager refill thread.

  @section license License

  Licensed to the Apache Software Foundation (ASF) under one or more contributor license
  agreements.  See the NOTICE file distributed with this work for additional information regarding
  copyright ownership.  The ASF licenses this file to you under the Apache License, Version 2.0
  (the "License"); you may not use this file except in compliance with the License.  You may obtain
  a copy of the License at

      http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software distributed under the License
  is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
  or implied. See the License for the specific language governing permissions and limitations under
  the License.
*/

#include "limiter.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <thread>

// The test links limiter.cc without traffic_server or utilities.cc, so the ts API functions limiter.cc calls and the
// plugin's dbg_ctl are defined here.
namespace rate_limit_ns
{
DbgCtl dbg_ctl{PLUGIN_NAME};
}

void *
_TSmalloc(size_t size, const char * /* path */)
{
  return std::malloc(size);
}

void
TSfree(void *ptr)
{
  std::free(ptr);
}

void
TSError(const char *fmt, ...) noexcept
{
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stderr, fmt, args);
  va_end(args);
  std::fputc('\n', stderr);
}

TSReturnCode
TSStatFindName(const char * /* name */, int * /* idp */)
{
  return TS_ERROR;
}

int
TSStatCreate(const char * /* name */, TSRecordDataType /* type */, TSStatPersistence /* persist */, TSStatSync /* sync */)
{
  return TS_ERROR;
}

namespace
{
// RateBucket::refill() adds _max / (1000 / BUCKET_REFILL_INTERVAL) per tick, which rounds down to 0 for a rate below
// 40, so the rate has to be at least that for the bucket to fill. The step is a function-local static that the first
// bucket refilled in the process fixes for every later bucket, so any further case here should use this same rate.
constexpr uint32_t TEST_RATE = 1000;

// Generous so a loaded sanitizer run under ctest -j still sees the first refill.
constexpr auto REFILL_DEADLINE = std::chrono::seconds(10);

bool
wait_for_refill(const BucketManager::RateBucket &bucket)
{
  auto const deadline = std::chrono::steady_clock::now() + REFILL_DEADLINE;

  while (bucket.count() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(BUCKET_REFILL_INTERVAL);
  }
  return bucket.count() > 0;
}
} // namespace

// refill_thread() polls _running without _mutex while the destructor clears it, which is why the flag is atomic. With a
// plain bool, a TSan build (ENABLE_TSAN) reports a data race on every run, because the read that ends the thread's loop
// is unordered with the destructor's write. Waiting for the first refill puts the thread inside its loop before the
// destructor runs. CI has no TSan build, so there this checks only that the thread starts and refills; a join that never
// returns shows up only as the ctest timeout.
TEST_CASE("BucketManager refills a bucket and stops its refill thread", "[rate_limit][bucket_manager]")
{
  BucketManager manager;
  auto          bucket = manager.add(TEST_RATE);

  REQUIRE(wait_for_refill(*bucket));
  manager.remove(bucket);
}
