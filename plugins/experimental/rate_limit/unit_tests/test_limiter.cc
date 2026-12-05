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

// limiter.cc is linked without traffic_server, so the plugin API calls it makes resolve here.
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
// RateBucket::refill() computes its step once for every bucket in the process, so all buckets
// here share one rate to keep each case independent of which case runs first.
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

// The refill thread polls the running flag while the destructor clears it from another thread.
// In a regular build this checks that each manager starts its thread, refills, and joins on
// destruction. Only a local ENABLE_TSAN build can see the race on the flag itself; waiting for
// a refill first makes sure the thread is inside its loop when the destructor runs.
TEST_CASE("BucketManager starts and stops its refill thread", "[rate_limit][bucket_manager]")
{
  for (int i = 0; i < 20; ++i) {
    BucketManager manager;
    auto          bucket = manager.add(TEST_RATE);

    REQUIRE(wait_for_refill(*bucket));
    manager.remove(bucket);
  }
}

TEST_CASE("BucketManager refills a bucket in the background", "[rate_limit][bucket_manager]")
{
  BucketManager manager;
  auto          bucket = manager.add(TEST_RATE);

  CHECK(wait_for_refill(*bucket));
  CHECK(bucket->count() <= TEST_RATE);
  manager.remove(bucket);
}
