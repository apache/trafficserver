/**
  @file Test for Regex.cc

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

#include "tscore/Throttler.h"
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>
#include <vector>

using namespace std::literals;

TEST_CASE("Throttler", "[libts][Throttler]")
{
  auto const periodicity = 100ms;
  Throttler  throttler(periodicity);
  uint64_t   skipped_count = 0;

  // The first check should be allowed.
  CHECK_FALSE(throttler.is_throttled(skipped_count));

  // The first time this is called, none were skipped.
  CHECK(skipped_count == 0);

  // In rapid succession, do a few more that should be skipped.
  auto const expected_skip_count = 5u;
  for (auto i = 0u; i < expected_skip_count; ++i) {
    CHECK(throttler.is_throttled(skipped_count));
  }

  // Sleep more than enough time for the throttler to allow the following
  // check.
  std::this_thread::sleep_for(2 * periodicity);

  CHECK_FALSE(throttler.is_throttled(skipped_count));
  CHECK(skipped_count == expected_skip_count);
}

TEST_CASE("Throttler allows the first call whatever the host's uptime", "[libts][Throttler]")
{
  // The steady clock usually counts from boot. An interval longer than any
  // host's uptime checks the case of a host booted less than an interval ago,
  // such as a freshly started CI VM.
  using years = std::chrono::duration<int64_t, std::ratio<31556952>>;
  Throttler throttler(std::chrono::duration_cast<std::chrono::microseconds>(years{100}));
  uint64_t  skipped_count = 0;

  CHECK_FALSE(throttler.is_throttled(skipped_count));
  CHECK(skipped_count == 0);
  CHECK(throttler.is_throttled(skipped_count));
}

TEST_CASE("Throttler counts suppressions from concurrent callers", "[libts][Throttler]")
{
  // Long enough that only the first call is ever allowed.
  Throttler throttler(1h);
  uint64_t  skipped_count = 0;

  CHECK_FALSE(throttler.is_throttled(skipped_count));

  constexpr unsigned       n_threads        = 8;
  constexpr unsigned       calls_per_thread = 100000;
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < n_threads; ++t) {
    threads.emplace_back([&throttler] {
      uint64_t unused = 0;
      for (unsigned i = 0; i < calls_per_thread; ++i) {
        throttler.is_throttled(unused);
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  CHECK(throttler.reset_counter() == uint64_t{n_threads} * calls_per_thread);
}
