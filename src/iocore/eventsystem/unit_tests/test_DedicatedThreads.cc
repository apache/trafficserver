/** @file

  Unit tests for the dedicated thread table in EventProcessor.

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

#include <atomic>
#include <cerrno>
#include <thread>
#include <vector>

#include <fcntl.h>

using inkevent_test::EventProcessorListener;

CATCH_REGISTER_LISTENER(EventProcessorListener)

namespace
{

/// Start continuation for a dedicated thread; counts the threads that have run it. It frees itself, because
/// only its thread knows when the start event is done with it.
class StartContinuation : public Continuation
{
public:
  explicit StartContinuation(std::atomic<int> &started) : Continuation(nullptr), _started(started)
  {
    SET_HANDLER(&StartContinuation::handle_event);
  }

  int
  handle_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    _started.fetch_add(1, std::memory_order_release);
    delete this;
    return EVENT_DONE;
  }

private:
  std::atomic<int> &_started;
};

// Static so a handler that runs after a timed-out case has failed still has a counter to update.
std::atomic<int> started{0};

int
count_active_dthreads()
{
  int n = 0;
  for ([[maybe_unused]] EThread *et : eventProcessor.active_dthreads()) {
    ++n;
  }
  return n;
}

} // namespace

// The stats sync task walks the dedicated threads on its own thread while
// accept and logging threads are still being spawned during startup. Without
// release/acquire on n_dthreads, x86 ordering hides the race, so the null-entry
// check rarely trips there; ThreadSanitizer reports the unordered access on any CPU.
TEST_CASE("active_dthreads can be walked while dedicated threads spawn", "[iocore]")
{
  constexpr int SPAWNS = 64;

  // eventProcessor outlives this case and may already hold dedicated threads.
  int const already = count_active_dthreads();

  std::atomic<bool> is_spawning{true};
  std::atomic<bool> is_walking{false};
  std::atomic<int>  null_entries{0};
  std::thread       walker([&]() {
    is_walking.store(true, std::memory_order_release);
    while (is_spawning.load(std::memory_order_acquire)) {
      for (EThread *et : eventProcessor.active_dthreads()) {
        if (et == nullptr) {
          null_entries.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  });

  // Spawn only once the walker runs, so the walks overlap the spawns.
  while (!is_walking.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  for (int i = 0; i < SPAWNS; ++i) {
    CHECK(eventProcessor.spawn_thread(new StartContinuation(started), "[TEST_DTHREAD]") != nullptr);
  }
  is_spawning.store(false, std::memory_order_release);
  walker.join();

  // Every spawned thread must run its start handler; the deadline makes one that never starts a failure, not a hang.
  auto const deadline = std::chrono::steady_clock::now() + inkevent_test::DEFAULT_TIMEOUT;
  while (started.load(std::memory_order_acquire) < SPAWNS && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  REQUIRE(started.load(std::memory_order_acquire) == SPAWNS);

  CHECK(null_entries.load() == 0);

  int walked = 0;
  for (EThread *et : eventProcessor.active_dthreads()) {
    CHECK(et != nullptr);
    ++walked;
  }
  CHECK(walked == already + SPAWNS);
}

// EThread(ThreadType, int) opens a descriptor to wake the thread: an eventfd, or a pipe where there is no eventfd.
// TSThreadCreate and TSThreadInit build their threads that way and TSThreadDestroy deletes them, so unless the
// destructor closes it, every plugin thread leaks it.
TEST_CASE("Deleting an EThread closes its wakeup descriptors", "[iocore]")
{
  for (int i = 0; i < 3; ++i) {
    EThread *thread = new EThread(DEDICATED, -1);
#if HAVE_EVENTFD
    std::vector<int> const fds{thread->evfd};
#else
    std::vector<int> const fds{thread->evpipe[0], thread->evpipe[1]};
#endif
    for (int fd : fds) {
      REQUIRE(fd >= 0);
      REQUIRE(fcntl(fd, F_GETFD) != -1);
    }

    delete thread;

    for (int fd : fds) {
      errno = 0;
      CHECK(fcntl(fd, F_GETFD) == -1);
      CHECK(errno == EBADF);
    }
  }
}

#if !TS_USE_MALLOC_ALLOCATOR
TEST_CASE("Deleting an EThread returns cached objects to their allocator", "[iocore][freelist]")
{
  struct InspectableAllocator : Allocator {
    using Allocator::Allocator;

    auto
    used() const
    {
      return fl->used;
    }
  };

  InspectableAllocator events{"test-thread-event-freelist", sizeof(void *)};
  InspectableAllocator buffers{"test-thread-io-freelist", sizeof(void *)};
  auto const           events_before  = events.used();
  auto const           buffers_before = buffers.used();
  {
    EThread thread(DEDICATED, -1);
    auto   &event_cache = thread_freelist(thread.eventAllocator, events);
    event_cache.push(events.alloc_void());
    event_cache.push(events.alloc_void());
    thread_freelist(thread.ioAllocator, buffers).push(buffers.alloc_void());
    CHECK(events.used() == events_before + 2);
    CHECK(buffers.used() == buffers_before + 1);
  }
  CHECK(events.used() == events_before);
  CHECK(buffers.used() == buffers_before);
}
#endif
