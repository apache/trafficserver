/** @file

  Catch-based tests for scheduling after the event system has shut down.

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

#include "inkevent_test_fixtures.h"

#include <tscore/TSSystemState.h>
#include <tscore/ink_queue.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>

using inkevent_test::CountingContinuation;

namespace
{

#if TS_USE_MALLOC_ALLOCATOR
/// The allocator keeps no counts in this build.
int64_t
events_in_use()
{
  return 0;
}
#else
/// Events taken from eventAllocator and not given back, or -1 if it isn't listed.
int64_t
events_in_use()
{
  // A memory stream keeps the dump off the filesystem.
  char  *dump      = nullptr;
  size_t dump_size = 0;
  FILE  *f         = open_memstream(&dump, &dump_size);
  REQUIRE(f != nullptr);
  ink_freelists_dump(f);
  fclose(f);
  std::istringstream lines{
    std::string{dump, dump_size}
  };
  free(dump);

  int64_t     in_use = -1;
  std::string line;
  while (std::getline(lines, line)) {
    // The fourth column counts the items in use.
    uint64_t count = 0;
    if (line.find("memory/eventAllocator") != std::string::npos &&
        sscanf(line.c_str(), "%*u | %*u | %*u | %" SCNu64, &count) == 1) {
      in_use = static_cast<int64_t>(count);
      break;
    }
  }
  return in_use;
}
#endif

} // namespace

// The event system is never started here, so no other thread moves the count.
// The shutdown flag can't be cleared, so this needs its own executable.
TEST_CASE("scheduling after the event system shuts down frees the event", "[iocore]")
{
  CountingContinuation cont{new_ProxyMutex()};

  TSSystemState::shut_down_event_system();

  int64_t const before = events_in_use();
  REQUIRE(before >= 0);

  SECTION("on the event processor")
  {
    CHECK(eventProcessor.schedule_imm(&cont) == nullptr);
    CHECK(eventProcessor.schedule_at(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(eventProcessor.schedule_in(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(eventProcessor.schedule_every(&cont, HRTIME_SECONDS(1)) == nullptr);
  }

  SECTION("on a dedicated thread")
  {
    auto thread = std::make_unique<EThread>(DEDICATED, nullptr);

    CHECK(thread->schedule_imm(&cont) == nullptr);
    CHECK(thread->schedule_at(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(thread->schedule_in(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(thread->schedule_every(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(thread->schedule_imm_local(&cont) == nullptr);
    CHECK(thread->schedule_at_local(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(thread->schedule_in_local(&cont, HRTIME_SECONDS(1)) == nullptr);
    CHECK(thread->schedule_every_local(&cont, HRTIME_SECONDS(1)) == nullptr);
  }

  CHECK(events_in_use() == before);
}
