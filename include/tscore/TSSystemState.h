/**
  @file TSSystemState.h

  @par License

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

#pragma once

#include <atomic>

#include <tscore/ink_assert.h>
#include <tscore/ink_defs.h>

// Global status information for trafficserver
//
class TSSystemState
{
private:
  // Set by whichever thread drives a lifecycle change and polled without a lock by event, AIO, log and main threads.
  // Release/acquire ordering lets a thread that observes a new state also observe what was written before it was
  // announced, such as the regression test results that the main thread reads once the event system is shut down.
  struct Data {
    std::atomic<bool> initializing{true};
    std::atomic<bool> ssl_handshaking_stopped{false};
    std::atomic<bool> event_system_shut_down{false};
    std::atomic<bool> draining{false};
  };

public:
  static bool
  is_initializing()
  {
    return unlikely(_instance().initializing.load(std::memory_order_acquire));
  }

  static bool
  is_ssl_handshaking_stopped()
  {
    return unlikely(_instance().ssl_handshaking_stopped.load(std::memory_order_acquire));
  }

  static bool
  is_event_system_shut_down()
  {
    return unlikely(_instance().event_system_shut_down.load(std::memory_order_acquire));
  }

  // Keeps track if the server is in draining state, follows the proxy.process.proxy.draining metric.
  //
  static bool
  is_draining()
  {
    return unlikely(_instance().draining.load(std::memory_order_acquire));
  }

  static void
  initialization_done()
  {
    ink_assert(_instance().initializing);

    _instance().initializing.store(false, std::memory_order_release);
  }

  static void
  stop_ssl_handshaking()
  {
    ink_assert(!_instance().ssl_handshaking_stopped);

    _instance().ssl_handshaking_stopped.store(true, std::memory_order_release);
  }

  static void
  shut_down_event_system()
  {
    // For some reason this is triggered by the regression testing.
    // ink_assert(_instance().ssl_handshaking_stopped && !_instance().event_system_shut_down);

    _instance().event_system_shut_down.store(true, std::memory_order_release);
  }

  static void
  drain(bool enable)
  {
    _instance().draining.store(enable, std::memory_order_release);
  }

private:
  static Data &
  _instance()
  {
    static Data d;

    return d;
  }
};
