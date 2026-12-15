/** @file

  Unit tests for EventProcessor::assign_affinity_by_type.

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

using inkevent_test::EventProcessorListener;

CATCH_REGISTER_LISTENER(EventProcessorListener)

namespace
{

// Continuation's constructor is protected; the tests only need an object with a mutex and an affinity.
struct TestCont : public Continuation {
  TestCont() : Continuation(new_ProxyMutex()) {}
};

} // namespace

TEST_CASE("assign_affinity_by_type with a mutex that no thread holds", "[iocore][eventsystem]")
{
  TestCont cont;
  REQUIRE(cont.mutex->thread_holding == nullptr);

  SECTION("no affinity yet")
  {
    EThread *t = eventProcessor.assign_affinity_by_type(&cont, ET_CALL);
    REQUIRE(t != nullptr);
    CHECK(t->is_event_type(ET_CALL));
    CHECK(cont.getThreadAffinity() == t);
  }

  SECTION("affinity already set to a thread of the right type")
  {
    EThread *affinity = eventProcessor.assign_thread(ET_CALL);
    REQUIRE(affinity != nullptr);
    cont.setThreadAffinity(affinity);

    CHECK(eventProcessor.assign_affinity_by_type(&cont, ET_CALL) == affinity);
    CHECK(cont.getThreadAffinity() == affinity);
  }
}

TEST_CASE("assign_affinity_by_type with a mutex held by a thread of another type", "[iocore][eventsystem]")
{
  // The test's main thread is an EThread, but not an ET_CALL thread.
  EThread *self = this_ethread();
  REQUIRE(self != nullptr);
  REQUIRE_FALSE(self->is_event_type(ET_CALL));

  TestCont cont;
  SCOPED_MUTEX_LOCK(lock, cont.mutex, self);
  REQUIRE(cont.mutex->thread_holding == self);

  EThread *t = eventProcessor.assign_affinity_by_type(&cont, ET_CALL);
  REQUIRE(t != nullptr);
  CHECK(t != self);
  CHECK(t->is_event_type(ET_CALL));
  CHECK(cont.getThreadAffinity() == t);
}
