/** @file

  Catch based unit tests for connect_re() returned Action handling (#14194).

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

#include "../P_Socks.h"
#include "../P_UnixNet.h"
#include "../P_UnixNetProcessor.h"
#include "iocore/net/NetProcessor.h"
#include "iocore/net/NetVConnection.h"
#include "records/RecCore.h"
#include "tscore/ink_inet.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace
{

struct ConnectTestCont : public Continuation {
  std::atomic<int> events{0};
  std::atomic<int> last_event{0};

  explicit ConnectTestCont() : Continuation(new_ProxyMutex()) { SET_HANDLER(&ConnectTestCont::handle_event); }

  int
  handle_event(int event, void * /* data */)
  {
    last_event.store(event);
    events.fetch_add(1);
    return EVENT_DONE;
  }
};

struct SocksTestConfigGuard {
  int                        socks_needed{};
  unsigned char              default_version{};
  int                        server_connect_timeout{};
  int                        per_server_connection_attempts{};
  int                        connection_attempts{};
  int                        accept_enabled{};
  std::optional<std::string> default_servers;

  SocksTestConfigGuard(int per_server_attempts, int total_attempts)
  {
    auto *conf                     = netProcessor.socks_conf_stuff;
    socks_needed                   = conf->socks_needed;
    default_version                = conf->default_version;
    server_connect_timeout         = conf->server_connect_timeout;
    per_server_connection_attempts = conf->per_server_connection_attempts;
    connection_attempts            = conf->connection_attempts;
    accept_enabled                 = conf->accept_enabled;
    default_servers                = RecGetRecordStringAlloc("proxy.config.socks.default_servers");

    conf->socks_needed                   = 1;
    conf->default_version                = 5;
    conf->server_connect_timeout         = 0;
    conf->per_server_connection_attempts = per_server_attempts;
    conf->connection_attempts            = total_attempts;
    conf->accept_enabled                 = 0;
    RecSetRecordString("proxy.config.socks.default_servers", "127.0.0.1:1080", REC_SOURCE_EXPLICIT);
    SocksServerConfig::startup();
  }

  ~SocksTestConfigGuard()
  {
    auto *conf                           = netProcessor.socks_conf_stuff;
    conf->socks_needed                   = socks_needed;
    conf->default_version                = default_version;
    conf->server_connect_timeout         = server_connect_timeout;
    conf->per_server_connection_attempts = per_server_connection_attempts;
    conf->connection_attempts            = connection_attempts;
    conf->accept_enabled                 = accept_enabled;
    if (default_servers) {
      RecSetRecordString("proxy.config.socks.default_servers", default_servers->c_str(), REC_SOURCE_EXPLICIT);
    }
    SocksServerConfig::startup();
  }
};

struct InlineConnectRunner : public Continuation {
  Continuation           *target_cont = nullptr;
  IpEndpoint              target{};
  NetVCOptions const     &opt;
  Action                 *returned_action = nullptr;
  bool                    cancel_on_return{false};
  std::mutex              mu;
  std::condition_variable cv;
  bool                    done{false};

  InlineConnectRunner(Continuation *c, IpEndpoint dst, NetVCOptions const &o, bool cancel)
    : Continuation(new_ProxyMutex()), target_cont(c), target(dst), opt(o), cancel_on_return(cancel)
  {
    SET_HANDLER(&InlineConnectRunner::run);
  }

  int
  run(int /* event */, Event * /* e */)
  {
    MUTEX_TRY_LOCK(lock, target_cont->mutex, this_ethread());
    REQUIRE(lock.is_locked());
    returned_action = netProcessor.connect_re(target_cont, &target.sa, opt);
    if (cancel_on_return && returned_action != ACTION_RESULT_DONE && returned_action != nullptr) {
      returned_action->cancel();
    }
    {
      std::lock_guard<std::mutex> lk(mu);
      done = true;
    }
    cv.notify_one();
    return EVENT_DONE;
  }

  void
  wait()
  {
    std::unique_lock<std::mutex> lk(mu);
    REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return done; }));
  }
};

} // namespace

TEST_CASE("UnixNetProcessor::connect_re returns cancellable Action on SOCKS retry and DONE when exhausted",
          "[net][connect_re][socks]")
{
  IpEndpoint target{};
  REQUIRE(ats_ip_pton("198.51.100.1:80", &target) == 0);

  NetVCOptions opt;
  opt.addr_binding = NetVCOptions::INTF_ADDR;
  REQUIRE(opt.local_ip.load("192.0.2.1") == 0);

  SECTION("pending SOCKS retry returns a cancellable Action")
  {
    SocksTestConfigGuard guard(2, 2);
    ConnectTestCont      cont;
    InlineConnectRunner  runner(&cont, target, opt, true);
    eventProcessor.schedule_imm(&runner, ET_NET);
    runner.wait();

    CHECK(runner.returned_action != ACTION_RESULT_DONE);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(cont.events.load() == 0);
  }

  SECTION("synchronously exhausted SOCKS servers return ACTION_RESULT_DONE")
  {
    SocksTestConfigGuard guard(1, 1);
    ConnectTestCont      cont;
    InlineConnectRunner  runner(&cont, target, opt, false);
    eventProcessor.schedule_imm(&runner, ET_NET);
    runner.wait();

    CHECK(runner.returned_action == ACTION_RESULT_DONE);
    CHECK(cont.events.load() == 1);
    CHECK(cont.last_event.load() == NET_EVENT_OPEN_FAILED);
  }
}
