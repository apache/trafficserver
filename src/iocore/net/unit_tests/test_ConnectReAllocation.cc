/** @file

  Unit test for the thread whose freelist UnixNetProcessor::connect_re allocates the new VC from.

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

#include "../P_UnixNet.h"
#include "../P_UnixNetProcessor.h"
#include "../P_UnixNetVConnection.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{

// Waits for the result of connect_re() and closes the VC if the connect succeeded.
class ConnectWaiter : public Continuation
{
public:
  ConnectWaiter() : Continuation(new_ProxyMutex()) { SET_HANDLER(&ConnectWaiter::handle); }

  int
  handle(int event, void *data)
  {
    if (event == NET_EVENT_OPEN) {
      static_cast<NetVConnection *>(data)->do_io_close();
    }
    done.store(true, std::memory_order_release);
    return EVENT_DONE;
  }

  bool
  wait(std::chrono::seconds timeout)
  {
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (!done.load(std::memory_order_acquire)) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
  }

  std::atomic<bool> done{false};
};

} // namespace

TEST_CASE("connect_re allocates the VC from the calling thread's freelist", "[net][connect_re]")
{
  // The test's main thread is an EThread, but not an ET_NET thread, so connect_re() runs the VC on another thread.
  EThread *self = this_ethread();
  REQUIRE(self != nullptr);
  REQUIRE_FALSE(self->is_event_type(ET_NET));

  // Put one VC on this thread's freelist, so we can see whether connect_re() takes it.
  UnixNetVConnection *seed = THREAD_ALLOC_INIT(netVCAllocator, self);
  THREAD_FREE(seed, netVCAllocator, self);
  int const allocated_before = self->netVCAllocator.allocated;
  REQUIRE(allocated_before > 0);

  // A bound socket that isn't listening, so the connect is refused and the VC is freed on its own thread.
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  REQUIRE(bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
  socklen_t len = sizeof(addr);
  REQUIRE(getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0);

  auto *waiter = new ConnectWaiter;
  {
    SCOPED_MUTEX_LOCK(lock, waiter->mutex, self);
    netProcessor.connect_re(waiter, reinterpret_cast<sockaddr *>(&addr), NetVCOptions{});
  }

  // Only this thread uses its own freelist, so this check doesn't race with the ET_NET thread.
  CHECK(self->netVCAllocator.allocated == allocated_before - 1);

  REQUIRE(waiter->wait(std::chrono::seconds(10)));
  // The handler runs with the waiter's mutex held. Taking it here makes sure the handler has returned.
  {
    SCOPED_MUTEX_LOCK(lock, waiter->mutex, self);
  }
  close(fd);
  delete waiter;
}
