/** @file

  Catch based unit tests for QUICNetProcessor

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

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include "iocore/eventsystem/EventSystem.h"
#include "iocore/net/Net.h"
#include "../P_QUICNetProcessor.h"

namespace
{
class OpenFailedTestCont : public Continuation
{
public:
  explicit OpenFailedTestCont(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&OpenFailedTestCont::handle_event); }

  int
  handle_event(int event, void *data)
  {
    called = true;
    this->event = event;
    this->data  = data;
    return EVENT_DONE;
  }

  bool  called = false;
  int   event  = 0;
  void *data   = nullptr;
};
} // namespace

TEST_CASE("QUICNetProcessor::connect_re delivers NET_EVENT_OPEN_FAILED on socket failure", "[net][quic]")
{
  EThread *t = this_ethread();
  REQUIRE(t != nullptr);

  OpenFailedTestCont cont{new_ProxyMutex()};
  SCOPED_MUTEX_LOCK(lock, cont.mutex, t);

  // AF_UNSPEC causes UDPNetProcessor::CreateUDPSocket (and OpenSSLQUICNetProcessor) to fail immediately.
  sockaddr invalid_addr{};
  invalid_addr.sa_family = AF_UNSPEC;

  NetVCOptions opt;
  opt.ip_proto = NetVCOptions::USE_UDP;

  Action *action = quic_NetProcessor.connect_re(&cont, &invalid_addr, opt);
  CHECK(action == ACTION_IO_ERROR);
  CHECK(cont.called);
  CHECK(cont.event == NET_EVENT_OPEN_FAILED);
  CHECK(reinterpret_cast<intptr_t>(cont.data) < 0);
}
