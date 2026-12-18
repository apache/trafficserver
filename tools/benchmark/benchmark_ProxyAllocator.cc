/** @file

Simple benchmark for ProxyAllocator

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

#define CATCH_CONFIG_ENABLE_BENCHMARKING
#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>

#include "iocore/eventsystem/Thread.h"
#include "tscore/Allocator.h"

namespace
{
class BThread : public Thread
{
public:
  void
  set_specific() override
  {
    Thread::set_specific();
  }

  void
  execute() override
  {
  }
};

struct BItem {
  char buffer[128];
};

} // namespace

// THREAD_ALLOC/FREE selects a Thread freelist by the global allocator's name.
ClassAllocator<BItem, false> ioAllocator("io");

#define OLD_THREAD_FREE(_p, _a, _t)                                                               \
  do {                                                                                            \
    ::_a.destroy_if_enabled(_p);                                                                  \
    if (!cmd_disable_pfreelist) {                                                                 \
      auto &cache    = _t->_a;                                                                    \
      *(char **)_p   = (char *)cache.freelist;                                                    \
      cache.freelist = _p;                                                                        \
      cache.allocated++;                                                                          \
      if (thread_freelist_high_watermark > 0 && cache.allocated > thread_freelist_high_watermark) \
        cache.trim(thread_freelist_low_watermark);                                                \
    } else {                                                                                      \
      ::_a.raw().free_void(_p);                                                                   \
    }                                                                                             \
  } while (0)

TEST_CASE("ProxyAllocator", "[iocore]")
{
  auto bench_thread = std::make_unique<BThread>();
  bench_thread->set_specific();
  // The legacy path bypasses push(), so bind its backing allocator up front.
  if (!cmd_disable_pfreelist) {
    bench_thread->ioAllocator.push(ioAllocator.raw(), ioAllocator.alloc());
  }
  int count = 10000;

  // set higher than iteration count so the freeup doesn't run during benchmark
  thread_freelist_high_watermark = count + 1;

  BENCHMARK("thread_free old")
  {
    auto items = std::vector<BItem *>();
    items.reserve(count);
    for (int i = 0; i < count; i++) {
      auto *item = THREAD_ALLOC(ioAllocator, this_thread());
      items.push_back(item);
    }

    for (auto item : items) {
      OLD_THREAD_FREE(item, ioAllocator, this_thread());
    }
    return bench_thread->ioAllocator.allocated;
  };

  BENCHMARK("thread_free new")
  {
    auto items = std::vector<BItem *>();
    items.reserve(count);
    for (int i = 0; i < count; i++) {
      auto *item = THREAD_ALLOC(ioAllocator, this_thread());
      items.push_back(item);
    }

    for (auto item : items) {
      THREAD_FREE(item, ioAllocator, this_thread());
    }
    return bench_thread->ioAllocator.allocated;
  };
}
