/** @file

  Catch2 unit tests for EThread::schedule_spawn start event delivery.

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

#include <tscore/ink_thread.h>

#include <atomic>
#include <memory>

using inkevent_test::AtomicFlag;
using inkevent_test::DEFAULT_TEST_STACKSIZE;
using inkevent_test::EventProcessorListener;

CATCH_REGISTER_LISTENER(EventProcessorListener)

namespace
{

class SpawnProbeContinuation : public Continuation
{
public:
  explicit SpawnProbeContinuation(ProxyMutex *amutex = nullptr) : Continuation(amutex)
  {
    SET_HANDLER(&SpawnProbeContinuation::handle_event);
  }

  AtomicFlag                called;
  std::atomic<int>          call_count{0};
  std::atomic<int>          received_event{-1};
  std::atomic<void *>       received_cookie{nullptr};
  std::atomic<EThread *>    received_ethread{nullptr};
  std::atomic<EThread *>    event_ethread{nullptr};
  std::atomic<ProxyMutex *> event_mutex{nullptr};
  std::atomic<bool>         mutex_held{false};

private:
  int
  handle_event(int event, Event *e)
  {
    EThread *self = this_ethread();

    received_event.store(event, std::memory_order_release);
    if (e != nullptr) {
      received_cookie.store(e->cookie, std::memory_order_release);
      event_ethread.store(e->ethread, std::memory_order_release);
      event_mutex.store(e->mutex.get(), std::memory_order_release);
      mutex_held.store(e->mutex != nullptr && e->mutex->thread_holding == self, std::memory_order_release);
    }
    received_ethread.store(self, std::memory_order_release);
    call_count.fetch_add(1, std::memory_order_release);
    called.set();
    return EVENT_DONE;
  }
};

void
run_and_join_dedicated_thread(std::unique_ptr<EThread> &thread, std::unique_ptr<SpawnProbeContinuation> &cont,
                              char const *thread_name)
{
  thread->start(thread_name, nullptr, DEFAULT_TEST_STACKSIZE);
  bool const completed = cont->called.wait_until_set();
  if (!completed) {
    // Keep the thread and continuation alive if the handler timed out before returning.
    static_cast<void>(cont.release());
    static_cast<void>(thread.release());
  }
  REQUIRE(completed);
  ink_thread_join(thread->tid);
}

} // namespace

TEST_CASE("EThread::schedule_spawn delivers a non-default event code and cookie", "[inkevent][ethread]")
{
  constexpr int CUSTOM_SPAWN_EVENT = SIMPLE_EVENT_EVENTS_START + 42;
  int           payload            = 99;

  auto cont   = std::make_unique<SpawnProbeContinuation>();
  auto thread = std::make_unique<EThread>(DEDICATED, nullptr);

  Event *scheduled = thread->schedule_spawn(cont.get(), CUSTOM_SPAWN_EVENT, &payload);
  REQUIRE(scheduled != nullptr);
  REQUIRE(scheduled->callback_event == CUSTOM_SPAWN_EVENT);
  REQUIRE(scheduled->cookie == &payload);

  run_and_join_dedicated_thread(thread, cont, "[TEST_SPAWN_EV]");

  CHECK(cont->call_count.load(std::memory_order_acquire) == 1);
  CHECK(cont->received_event.load(std::memory_order_acquire) == CUSTOM_SPAWN_EVENT);
  CHECK(cont->received_cookie.load(std::memory_order_acquire) == &payload);
  CHECK(cont->received_ethread.load(std::memory_order_acquire) == thread.get());
  CHECK(cont->event_ethread.load(std::memory_order_acquire) == thread.get());
  CHECK(cont->event_mutex.load(std::memory_order_acquire) == thread->mutex.get());
  CHECK(cont->mutex_held.load(std::memory_order_acquire));
  CHECK(thread->start_event == nullptr);
}

TEST_CASE("EThread::schedule_spawn defaults to EVENT_IMMEDIATE and null cookie", "[inkevent][ethread]")
{
  auto cont   = std::make_unique<SpawnProbeContinuation>();
  auto thread = std::make_unique<EThread>(DEDICATED, nullptr);

  Event *scheduled = thread->schedule_spawn(cont.get());
  REQUIRE(scheduled != nullptr);
  REQUIRE(scheduled->callback_event == EVENT_IMMEDIATE);
  REQUIRE(scheduled->cookie == nullptr);

  run_and_join_dedicated_thread(thread, cont, "[TEST_SPAWN_DEF]");

  CHECK(cont->call_count.load(std::memory_order_acquire) == 1);
  CHECK(cont->received_event.load(std::memory_order_acquire) == EVENT_IMMEDIATE);
  CHECK(cont->received_cookie.load(std::memory_order_acquire) == nullptr);
  CHECK(cont->mutex_held.load(std::memory_order_acquire));
  CHECK(thread->start_event == nullptr);
}

TEST_CASE("EThread::schedule_spawn replaces an earlier spawn event before start", "[inkevent][ethread]")
{
  constexpr int FIRST_EVENT   = SIMPLE_EVENT_EVENTS_START + 10;
  constexpr int SECOND_EVENT  = SIMPLE_EVENT_EVENTS_START + 20;
  int           first_cookie  = 1;
  int           second_cookie = 2;

  auto first_cont  = std::make_unique<SpawnProbeContinuation>();
  auto second_cont = std::make_unique<SpawnProbeContinuation>();
  auto thread      = std::make_unique<EThread>(DEDICATED, nullptr);

  REQUIRE(thread->schedule_spawn(first_cont.get(), FIRST_EVENT, &first_cookie) != nullptr);
  REQUIRE(thread->schedule_spawn(second_cont.get(), SECOND_EVENT, &second_cookie) != nullptr);

  run_and_join_dedicated_thread(thread, second_cont, "[TEST_SPAWN_REP]");

  CHECK(first_cont->call_count.load(std::memory_order_acquire) == 0);
  CHECK(second_cont->call_count.load(std::memory_order_acquire) == 1);
  CHECK(second_cont->received_event.load(std::memory_order_acquire) == SECOND_EVENT);
  CHECK(second_cont->received_cookie.load(std::memory_order_acquire) == &second_cookie);
  CHECK(thread->start_event == nullptr);
}

TEST_CASE("EventProcessor::spawn_thread delivers EVENT_IMMEDIATE on the dedicated thread", "[inkevent][ethread]")
{
  auto cont = std::make_unique<SpawnProbeContinuation>();

  Event *scheduled = eventProcessor.spawn_thread(cont.get(), "[TEST_DTHREAD_EV]", DEFAULT_TEST_STACKSIZE);
  REQUIRE(scheduled != nullptr);

  bool const completed = cont->called.wait_until_set();
  if (!completed) {
    static_cast<void>(cont.release());
  }
  REQUIRE(completed);

  CHECK(cont->call_count.load(std::memory_order_acquire) == 1);
  CHECK(cont->received_event.load(std::memory_order_acquire) == EVENT_IMMEDIATE);
  CHECK(cont->mutex_held.load(std::memory_order_acquire));
}

TEST_CASE("EventProcessor::spawn_event_threads delivers a scheduled spawn event on a regular thread", "[inkevent][ethread]")
{
  constexpr int GROUP_SPAWN_EVENT = SIMPLE_EVENT_EVENTS_START + 55;
  int           payload           = 55;

  auto            cont    = std::make_unique<SpawnProbeContinuation>();
  EventType const ev_type = eventProcessor.register_event_type("ET_SPAWN_TEST");
  REQUIRE(eventProcessor.schedule_spawn(cont.get(), ev_type, GROUP_SPAWN_EVENT, &payload) != nullptr);

  eventProcessor.spawn_event_threads(ev_type, 1, DEFAULT_TEST_STACKSIZE);

  bool const completed = cont->called.wait_until_set();
  if (!completed) {
    static_cast<void>(cont.release());
  }
  REQUIRE(completed);

  CHECK(cont->call_count.load(std::memory_order_acquire) == 1);
  CHECK(cont->received_event.load(std::memory_order_acquire) == GROUP_SPAWN_EVENT);
  CHECK(cont->received_cookie.load(std::memory_order_acquire) == &payload);
}
