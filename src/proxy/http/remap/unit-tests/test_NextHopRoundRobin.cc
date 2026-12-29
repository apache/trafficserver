/** @file

  Unit tests for the NextHopRoundRobin.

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

  @section details Details

  Unit testing the NextHopRoundRobin class.

 */

#include <catch2/catch_test_macros.hpp> /* catch unit-test framework */
#include <catch2/generators/catch_generators.hpp>
#include <algorithm>
#include <limits>
#include <string_view>
#include <vector>
#include <yaml-cpp/yaml.h>

#include "proxy/http/HttpSM.h"
#include "nexthop_test_stubs.h"
#include "proxy/http/remap/NextHopSelectionStrategy.h"
#include "proxy/http/remap/NextHopStrategyFactory.h"
#include "proxy/http/remap/NextHopRoundRobin.h"
#include "tsutil/YamlCfg.h"

namespace
{
constexpr char LARGER_PRIMARY[]   = R"(
groups:
  - - {host: p1, protocol: [{port: 80}]}
    - {host: p2, protocol: [{port: 80}]}
    - {host: p3, protocol: [{port: 80}]}
  - - {host: s1, protocol: [{port: 80}]}
)";
constexpr char LARGER_SECONDARY[] = R"(
groups:
  - - {host: p1, protocol: [{port: 80}]}
  - - {host: s1, protocol: [{port: 80}]}
    - {host: s2, protocol: [{port: 80}]}
    - {host: s3, protocol: [{port: 80}]}
)";
constexpr char EQUAL_GROUPS[]     = R"(
groups:
  - - {host: p1, protocol: [{port: 80}]}
    - {host: p2, protocol: [{port: 80}]}
  - - {host: s1, protocol: [{port: 80}]}
    - {host: s2, protocol: [{port: 80}]}
)";

NextHopRoundRobin
make_strategy(NHPolicyType policy, char const *ring_mode, char const *groups)
{
  auto node = YAML::Load(groups);

  node["go_direct"]             = false;
  node["failover"]["ring_mode"] = ring_mode;
  ts::Yaml::Map config{node};

  return NextHopRoundRobin("multigroup", policy, config);
}

struct RoundRobinRequest {
  HttpSM        sm;
  TSHttpTxn     txn    = reinterpret_cast<TSHttpTxn>(&sm);
  ParentResult &result = sm.t_state.parent_result;

  RoundRobinRequest()
  {
    cmd_disable_pfreelist = true;
    http_init();
    build_request(1, &sm, nullptr, "rabbit.net", nullptr);
  }

  ~RoundRobinRequest() { br_destroy(sm); }

  void
  expect_parent(NextHopRoundRobin &strategy, std::string_view expected)
  {
    strategy.findNextHop(txn);
    REQUIRE(result.result == ParentResultType::SPECIFIED);
    REQUIRE(result.hostname != nullptr);
    REQUIRE(result.hostname == expected);
  }
};
} // namespace

TEST_CASE_METHOD(RoundRobinRequest, "Round robin retries visit each available parent once", "[NextHopRoundRobin][multigroup]")
{
  struct TraversalCase {
    char const                   *description;
    char const                   *ring_mode;
    char const                   *groups;
    uint32_t                      start;
    std::vector<std::string_view> down;
    std::vector<std::string_view> expected;
  };

  constexpr uint32_t START_P1 = 0;
  constexpr uint32_t START_P3 = 2;
  auto const         test     = GENERATE(values<TraversalCase>({
    {"alternate from p3",                "alternate_ring", LARGER_PRIMARY,   START_P3, {},           {"p3", "s1", "p1", "p2"}},
    {"alternate with p3 down",           "alternate_ring", LARGER_PRIMARY,   START_P3, {"p3"},       {"s1", "p1", "p2"}      },
    {"alternate with extra secondaries", "alternate_ring", LARGER_SECONDARY, START_P1, {"p1", "s1"}, {"s2", "s3"}            },
    {"exhaust both groups",              "exhaust_ring",   EQUAL_GROUPS,     START_P1, {},           {"p1", "p2", "s1", "s2"}},
    {"exhaust with primaries down",      "exhaust_ring",   EQUAL_GROUPS,     START_P1, {"p1", "p2"}, {"s1", "s2"}            },
    {"alternate equal groups",           "alternate_ring", EQUAL_GROUPS,     START_P1, {},           {"p1", "s1", "p2", "s2"}},
  }));

  DYNAMIC_SECTION(test.description)
  {
    CAPTURE(test.description, test.ring_mode, test.start, test.down);
    auto strategy = make_strategy(NHPolicyType::RR_STRICT, test.ring_mode, test.groups);

    strategy.hst_index = test.start;
    for (auto const &group : strategy.host_groups) {
      for (auto const &host : group) {
        if (std::ranges::find(test.down, host->hostname) != test.down.end()) {
          host->set_unavailable();
        }
      }
    }

    for (auto expected : test.expected) {
      CAPTURE(expected);
      expect_parent(strategy, expected);
    }
    strategy.findNextHop(txn);
    CHECK(result.result == ParentResultType::FAIL);
    CHECK(result.hostname == nullptr);
    CHECK(result.port == 0);
    CHECK_FALSE(result.retry);
    strategy.findNextHop(txn);
    CHECK(result.result == ParentResultType::FAIL);
  }
}

TEST_CASE_METHOD(RoundRobinRequest, "A secondary can be due for retry while a primary is down", "[NextHopRoundRobin][multigroup]")
{
  auto  strategy = make_strategy(NHPolicyType::FIRST_LIVE, "exhaust_ring", EQUAL_GROUPS);
  auto &p2       = *strategy.host_groups[0][1];
  auto &s1       = *strategy.host_groups[1][0];

  strategy.go_direct = true;
  // Keep p2's retry window closed and s1's open regardless of test duration.
  p2.set_unavailable();
  s1.set_unavailable();
  p2.failCount = s1.failCount = 1;
  p2.failedAt                 = std::numeric_limits<time_t>::max() - sm.t_state.txn_conf->parent_retry_time;
  s1.failedAt                 = 1;

  expect_parent(strategy, "p1");
  expect_parent(strategy, "s1");
  REQUIRE(result.retry);

  strategy.host_groups[1][1]->set_unavailable();
  strategy.findNextHop(txn);
  CHECK(result.result == ParentResultType::DIRECT);
  CHECK_FALSE(result.retry);
}

TEST_CASE_METHOD(RoundRobinRequest, "Latched round robin remembers only the selected primary", "[NextHopRoundRobin][multigroup]")
{
  SECTION("recover after selecting a secondary outside the primary range")
  {
    auto strategy = make_strategy(NHPolicyType::RR_LATCHED, "exhaust_ring", LARGER_SECONDARY);

    strategy.host_groups[0][0]->set_unavailable();
    strategy.host_groups[1][0]->set_unavailable();
    expect_parent(strategy, "s2");

    strategy.host_groups[0][0]->set_available();
    result.reset();
    expect_parent(strategy, "p1");
  }

  SECTION("latch a primary selected on retry")
  {
    auto strategy = make_strategy(NHPolicyType::RR_LATCHED, "exhaust_ring", EQUAL_GROUPS);

    expect_parent(strategy, "p1");
    expect_parent(strategy, "p2");
    result.reset();
    expect_parent(strategy, "p2");
  }
}

SCENARIO("Testing NextHopRoundRobin class, using policy 'rr-strict'", "[NextHopRoundRobin]")
{
  time_t const now = time(nullptr); // Elapsed test time must not make down hosts retryable.
  // We need this to build a HdrHeap object in build_request();
  // No thread setup, forbid use of thread local allocators.
  cmd_disable_pfreelist = true;
  // Get all of the HTTP WKS items populated.
  http_init();

  GIVEN("Loading the round-robin-tests.yaml config for round robin 'rr-strict' tests.")
  {
    NextHopStrategyFactory          nhf(TS_SRC_DIR "/round-robin-tests.yaml");
    NextHopSelectionStrategy *const strategy = nhf.strategyInstance("rr-strict-exhaust-ring");

    WHEN("the config is loaded.")
    {
      THEN("the rr-strict strategy is ready for use.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);
        REQUIRE(strategy->policy_type == NHPolicyType::RR_STRICT);
      }
    }

    WHEN("making requests using a 'rr-strict' policy.")
    {
      HttpSM        sm;
      ParentResult *result = &sm.t_state.parent_result;
      TSHttpTxn     txnp   = reinterpret_cast<TSHttpTxn>(&sm);

      THEN("then testing rr-strict.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);

        // first request.
        build_request(10001, &sm, nullptr, "rabbit.net", nullptr);
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);

        // second request.
        build_request(10002, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p2.foo.com") == 0);

        // third request.
        build_request(10003, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);

        // did not reset result, kept it as last parent selected was p1.fo.com, mark it down and we should only select p2.foo.com
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);

        // fourth request, p1 is down should select p2.
        build_request(10004, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p2.foo.com") == 0);

        // fifth request, p1 is down should still select p2.
        build_request(10005, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p2.foo.com") == 0);

        // mark down p2.
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);

        // fifth request, p1 and p2 are both down, should get s1.bar.com from failover ring.
        build_request(10006, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "s1.bar.com") == 0);

        // sixth request, p1 and p2 are still down, should get s1.bar.com from failover ring.
        build_request(10007, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "s1.bar.com") == 0);

        // mark down s1.
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);

        // seventh request, p1, p2, s1 are down, should get s2.bar.com from failover ring.
        build_request(10008, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "s2.bar.com") == 0);

        // mark down s2.
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);

        // eighth request, p1, p2, s1, s2 are down, should get ParentResultType::DIRECT as go_direct is true
        build_request(10009, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(result->result == ParentResultType::DIRECT);

        // check that nextHopExists() returns false when all parents are down.
        CHECK(strategy->nextHopExists(txnp) == false);

        // Advance past the retry window to trigger a retry.
        time_t const retry_now = time(nullptr) + 5;

        // ninth request, p1 and p2 are still down, should get p2.foo.com as it will be retried
        build_request(10010, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, retry_now);
        REQUIRE(result->result == ParentResultType::SPECIFIED);
        CHECK(strcmp(result->hostname, "p2.foo.com") == 0);

        // tenth request, p1 should now be retried.
        build_request(10011, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, retry_now);
        REQUIRE(result->result == ParentResultType::SPECIFIED);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);
      }
      br_destroy(sm);
    }
  }
}

SCENARIO("Testing NextHopRoundRobin class, using policy 'first-live'", "[NextHopRoundRobin]")
{
  time_t const now = time(nullptr); // Elapsed test time must not make down hosts retryable.
  // We need this to build a HdrHeap object in build_request();
  // No thread setup, forbid use of thread local allocators.
  cmd_disable_pfreelist = true;
  // Get all of the HTTP WKS items populated.
  http_init();

  GIVEN("Loading the round-robin-tests.yaml config for round robin 'first-live' tests.")
  {
    NextHopStrategyFactory          nhf(TS_SRC_DIR "/round-robin-tests.yaml");
    NextHopSelectionStrategy *const strategy = nhf.strategyInstance("first-live");

    WHEN("the config is loaded.")
    {
      THEN("the 'first-live' strategy is available.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);
        REQUIRE(strategy->policy_type == NHPolicyType::FIRST_LIVE);
      }
    }

    WHEN("when using a strategy with a 'first-live' policy.")
    {
      HttpSM        sm;
      ParentResult *result = &sm.t_state.parent_result;
      TSHttpTxn     txnp   = reinterpret_cast<TSHttpTxn>(&sm);

      THEN("when making requests and marking down hosts.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);

        // first request.
        build_request(10012, &sm, nullptr, "rabbit.net", nullptr);
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);

        // second request.
        build_request(10013, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);

        // mark down p1.
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);

        // third request.
        build_request(10014, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, now);
        CHECK(strcmp(result->hostname, "p2.foo.com") == 0);

        // Advance past the retry window to trigger a retry.
        time_t const retry_now = time(nullptr) + 5;

        // fourth request, p1 should be marked for retry
        build_request(10015, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp, nullptr, retry_now);
        CHECK(strcmp(result->hostname, "p1.foo.com") == 0);
      }
      br_destroy(sm);
    }
  }
}

SCENARIO("Testing NextHopRoundRobin class, using policy 'rr-ip'", "[NextHopRoundRobin]")
{
  // We need this to build a HdrHeap object in build_request();
  // No thread setup, forbid use of thread local allocators.
  cmd_disable_pfreelist = true;
  // Get all of the HTTP WKS items populated.
  http_init();

  GIVEN("Loading the round-robin-tests.yaml config for round robin 'rr-ip' tests.")
  {
    NextHopStrategyFactory          nhf(TS_SRC_DIR "/round-robin-tests.yaml");
    NextHopSelectionStrategy *const strategy = nhf.strategyInstance("rr-ip");
    sockaddr_in                     sa1      = {};
    sockaddr_in                     sa2      = {};
    sa1.sin_port                             = 10000;
    sa1.sin_family                           = AF_INET;
    REQUIRE(inet_pton(AF_INET, "192.168.1.1", &(sa1.sin_addr)) == 1);
    sa2.sin_port   = 10001;
    sa2.sin_family = AF_INET;
    REQUIRE(inet_pton(AF_INET, "192.168.1.2", &(sa2.sin_addr)) == 1);
    HttpSM        sm;
    ParentResult *result = &sm.t_state.parent_result;
    TSHttpTxn     txnp   = reinterpret_cast<TSHttpTxn>(&sm);

    WHEN("the config is loaded.")
    {
      THEN("then the 'rr-strict' strategy is ready.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);
        REQUIRE(strategy->policy_type == NHPolicyType::RR_IP);
      }
    }

    WHEN("using the 'rr-strict' strategy.")
    {
      THEN("when making requests and marking down hosts.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);

        // call and test parentExists(), this call should not affect
        // findNextHop() round robin strict results
        CHECK(strategy->nextHopExists(txnp) == true);

        // first request.
        // memcpy(&rdata.client_ip, &sa1, sizeof(sa1));
        build_request(10016, &sm, &sa1, "rabbit.net", nullptr);
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p4.foo.com") == 0);

        // call and test parentExists(), this call should not affect
        // findNextHop round robin strict results.
        CHECK(strategy->nextHopExists(txnp) == true);

        // second request.
        // memcpy(&rdata.client_ip, &sa2, sizeof(sa2));
        build_request(10017, &sm, &sa2, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp);
        REQUIRE(result->hostname != nullptr);
        CHECK(strcmp(result->hostname, "p3.foo.com") == 0);

        // call and test parentExists(), this call should not affect
        // findNextHop() round robin strict results
        CHECK(strategy->nextHopExists(txnp) == true);

        // third  request with same client ip, result should still be p3
        build_request(10018, &sm, &sa2, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp);
        REQUIRE(result->hostname != nullptr);
        CHECK(strcmp(result->hostname, "p3.foo.com") == 0);

        // call and test parentExists(), this call should not affect
        // findNextHop() round robin strict results.
        CHECK(strategy->nextHopExists(txnp) == true);

        // fourth  request with same client ip and same result indicating a failure should result in p4
        // being selected.
        build_request(10019, &sm, &sa2, "rabbit.net", nullptr);
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p4.foo.com") == 0);
      }
    }
    br_destroy(sm);
  }
}

SCENARIO("Testing NextHopRoundRobin class, using policy 'latched'", "[NextHopRoundRobin]")
{
  // We need this to build a HdrHeap object in build_request();
  // No thread setup, forbid use of thread local allocators.
  cmd_disable_pfreelist = true;
  // Get all of the HTTP WKS items populated.
  http_init();

  GIVEN("Loading the round-robin-tests.yaml config for round robin 'latched' tests.")
  {
    NextHopStrategyFactory          nhf(TS_SRC_DIR "/round-robin-tests.yaml");
    NextHopSelectionStrategy *const strategy = nhf.strategyInstance("latched");

    WHEN("the config is loaded.")
    {
      THEN("then the 'latched' strategy is available.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);
        REQUIRE(strategy->policy_type == NHPolicyType::RR_LATCHED);
      }
    }

    WHEN("using a strategy having a 'latched' policy.")
    {
      HttpSM        sm;
      ParentResult *result = &sm.t_state.parent_result;
      TSHttpTxn     txnp   = reinterpret_cast<TSHttpTxn>(&sm);

      THEN("when making requests and marking down hosts.")
      {
        REQUIRE(nhf.strategies_loaded == true);
        REQUIRE(strategy != nullptr);

        // first request should select p3
        build_request(10020, &sm, nullptr, "rabbit.net", nullptr);
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p3.foo.com") == 0);

        // second request should select p3
        build_request(10021, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p3.foo.com") == 0);

        // third request, use previous result to simulate a failure, we should now select p4.
        build_request(10022, &sm, nullptr, "rabbit.net", nullptr);
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p4.foo.com") == 0);

        // fourth request we should be latched on p4
        build_request(10023, &sm, nullptr, "rabbit.net", nullptr);
        result->reset();
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p4.foo.com") == 0);

        // fifth request, use previous result to simulate a failure, we should now select p3.
        build_request(10024, &sm, nullptr, "rabbit.net", nullptr);
        strategy->findNextHop(txnp);
        CHECK(strcmp(result->hostname, "p3.foo.com") == 0);
      }
      br_destroy(sm);
    }
  }
}

SCENARIO("Testing NextHopHealthStatus failCount overflow saturation", "[NextHopHealthStatus]")
{
  // No thread setup, forbid use of thread local allocators.
  cmd_disable_pfreelist = true;
  http_init();

  GIVEN("Loading the round-robin-tests.yaml config for overflow test.")
  {
    NextHopStrategyFactory          nhf(TS_SRC_DIR "/round-robin-tests.yaml");
    NextHopSelectionStrategy *const strategy = nhf.strategyInstance("rr-strict-exhaust-ring");

    REQUIRE(nhf.strategies_loaded == true);
    REQUIRE(strategy != nullptr);

    WHEN("failCount is near UINT32_MAX and markNextHop is called")
    {
      HttpSM        sm;
      ParentResult *result = &sm.t_state.parent_result;
      TSHttpTxn     txnp   = reinterpret_cast<TSHttpTxn>(&sm);

      // Select a host so result is populated.
      build_request(20001, &sm, nullptr, "rabbit.net", nullptr);
      strategy->findNextHop(txnp);
      REQUIRE(result->result == ParentResultType::SPECIFIED);
      REQUIRE(result->hostname != nullptr);

      // Get the HostRecord for the selected host.
      std::shared_ptr<HostRecord> host_rec;
      for (auto &group : strategy->host_groups) {
        for (auto &h : group) {
          if (h->hostname == result->hostname) {
            host_rec = h;
            break;
          }
        }
        if (host_rec) {
          break;
        }
      }
      REQUIRE(host_rec != nullptr);

      // Set failCount to UINT32_MAX - 1 to test saturation.
      host_rec->failCount = UINT32_MAX - 1;
      host_rec->failedAt  = time(nullptr);

      // Set fail_threshold very high so set_unavailable doesn't interfere.
      extern char _my_txn_conf[];
      auto       *oride            = reinterpret_cast<OverridableHttpConfigParams *>(_my_txn_conf);
      oride->parent_fail_threshold = static_cast<int64_t>(UINT32_MAX) + 1;
      oride->parent_retry_time     = 30; // large retry window so we stay in the increment path

      THEN("failCount saturates at UINT32_MAX and does not wrap to 0")
      {
        // First markNextHop: UINT32_MAX-1 -> UINT32_MAX
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);
        CHECK(host_rec->failCount.load() == UINT32_MAX);

        // Second markNextHop: should stay at UINT32_MAX (saturated)
        strategy->markNextHop(txnp, result->hostname, result->port, NHCmd::MARK_DOWN);
        CHECK(host_rec->failCount.load() == UINT32_MAX);

        // Verify host is still available (threshold not met since threshold > UINT32_MAX)
        CHECK(host_rec->available.load() == true);
      }
      br_destroy(sm);
    }
  }
}
