/** @file

  Catch based unit tests for connection tracking configuration.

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

#include "iocore/net/ConnectionTracker.h"
#include "tscore/ink_inet.h"
#include "tsutil/Metrics.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>

TEST_CASE("Connection tracker server match conversion", "[libinknet][ConnectionTracker]")
{
  auto const &converter = ConnectionTracker::SERVER_MATCH_CONV;
  auto        match     = ConnectionTracker::MATCH_IP;

  REQUIRE(converter.store_int != nullptr);
  REQUIRE(converter.load_int != nullptr);

  SECTION("valid values round trip")
  {
    static constexpr std::array valid_values{
      ConnectionTracker::MATCH_IP,
      ConnectionTracker::MATCH_PORT,
      ConnectionTracker::MATCH_HOST,
      ConnectionTracker::MATCH_BOTH,
    };

    for (auto const expected : valid_values) {
      converter.store_int(&match, static_cast<MgmtInt>(expected));

      CHECK(match == expected);
      CHECK(converter.load_int(&match) == static_cast<MgmtInt>(expected));
    }
  }

  SECTION("invalid values are clamped")
  {
    converter.store_int(&match, -1);
    CHECK(match == ConnectionTracker::MATCH_IP);

    converter.store_int(&match, 95);
    CHECK(match == ConnectionTracker::MATCH_BOTH);
  }
}

namespace
{

constexpr std::string_view FQDN{"unit.test.origin"};

// Whether the published store enumerates this name. Deliberately for_each rather than lookup(),
// because enumeration is what traffic_ctl, the JSONRPC record lookup and stats_over_http walk, and
// so is what "published" means to an operator.
bool
is_published(std::string_view metric_name)
{
  bool found = false;

  ts::Metrics::instance().for_each(
    [&](std::string_view name, ts::Metrics::MetricType, int64_t) { found |= (name == metric_name); });

  return found;
}

std::string
group_metric(std::string_view stem, std::string_view addr)
{
  return std::string("proxy.process.http.per_server.").append(stem).append(".").append(FQDN).append(".").append(addr);
}

std::string
host_metric(std::string_view stem)
{
  return std::string("proxy.process.http.per_server.").append(stem).append(".").append(FQDN);
}

// One upstream connection, opened and closed, following the same path as production: HttpSM
// reserves and then drops the group into the PoolableSession, and the session releases it when the
// connection closes. Group::release() is what erases the group at a zero count, and only that makes
// the next transaction to the same upstream construct a fresh Group and re-evaluate
// metric_aggregate. TxnState::release() alone decrements without erasing.
void
open_and_close_connection(ConnectionTracker::TxnConfig const &txn, IpEndpoint const &addr)
{
  auto state = ConnectionTracker::obtain_outbound(txn, FQDN, addr);

  REQUIRE(state.is_active());
  state.reserve();

  auto group = state.drop();
  group->release();
}

ConnectionTracker::TxnConfig &
test_config()
{
  // config_init keeps pointers to these for the records callbacks, so they must outlive the test.
  static ConnectionTracker::GlobalConfig global;
  static ConnectionTracker::TxnConfig    txn;
  static bool                            initialized = false;

  if (!initialized) {
    ConnectionTracker::config_init(&global, &txn, [](const char *, RecDataT, RecData, void *) -> int { return REC_ERR_OKAY; });
    initialized = true;
  }

  return txn;
}

} // namespace

TEST_CASE("ConnectionTracker aggregate metric publication", "[libinknet][ConnectionTracker]")
{
  auto &txn = test_config();

  txn.metric_enabled = 1;
  txn.server_match   = ConnectionTracker::MATCH_BOTH;

  IpEndpoint addr;
  REQUIRE(ats_ip_pton("10.9.8.7:443", &addr) == 0);

  const std::string current_group = group_metric("current_connection", "10.9.8.7:443");
  const std::string total_group   = group_metric("total_connection", "10.9.8.7:443");
  const std::string blocked_group = group_metric("blocked_connection", "10.9.8.7:443");

  SECTION("AGGREGATE_NONE publishes the per group metrics and no aggregate")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_NONE;
    open_and_close_connection(txn, addr);

    CHECK(is_published(current_group));
    CHECK(is_published(total_group));
    CHECK(is_published(blocked_group));
    CHECK_FALSE(is_published(host_metric("current_connection.max")));
  }

  SECTION("AGGREGATE_GROUP publishes the per group metrics, the sums and the max")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_GROUP;
    open_and_close_connection(txn, addr);

    CHECK(is_published(current_group));
    CHECK(is_published(host_metric("current_connection")));
    CHECK(is_published(host_metric("total_connection")));
    CHECK(is_published(host_metric("blocked_connection")));
    CHECK(is_published(host_metric("current_connection.max")));
  }

  SECTION("AGGREGATE_MAX publishes the max and nothing else")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, addr);

    CHECK(is_published(host_metric("current_connection.max")));

    CHECK_FALSE(is_published(host_metric("current_connection")));
    CHECK_FALSE(is_published(host_metric("total_connection")));
    CHECK_FALSE(is_published(host_metric("blocked_connection")));
    CHECK_FALSE(is_published(current_group));
    CHECK_FALSE(is_published(total_group));
    CHECK_FALSE(is_published(blocked_group));
  }

  SECTION("AGGREGATE_SUM publishes the sums and the max, but not the per group metrics")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_SUM;
    open_and_close_connection(txn, addr);

    CHECK(is_published(host_metric("current_connection")));
    CHECK(is_published(host_metric("total_connection")));
    CHECK(is_published(host_metric("blocked_connection")));
    CHECK(is_published(host_metric("current_connection.max")));

    CHECK_FALSE(is_published(current_group));
    CHECK_FALSE(is_published(total_group));
    CHECK_FALSE(is_published(blocked_group));
  }

  SECTION("switching to AGGREGATE_MAX retracts already published per group metrics")
  {
    // The production sequence: run for a while with the per group metrics published, then change
    // the setting. Without a retraction the first set of names is published forever.
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_NONE;
    open_and_close_connection(txn, addr);
    REQUIRE(is_published(current_group));

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, addr);

    CHECK_FALSE(is_published(current_group));
    CHECK_FALSE(is_published(total_group));
    CHECK_FALSE(is_published(blocked_group));
    CHECK(is_published(host_metric("current_connection.max")));
  }

  SECTION("switching from AGGREGATE_SUM to AGGREGATE_MAX retracts the sums")
  {
    // The sums are aggregates rather than per group names, but they are published the same way and
    // so need withdrawing the same way when the setting stops asking for them.
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_SUM;
    open_and_close_connection(txn, addr);
    REQUIRE(is_published(host_metric("current_connection")));

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, addr);

    CHECK_FALSE(is_published(host_metric("current_connection")));
    CHECK_FALSE(is_published(host_metric("total_connection")));
    CHECK_FALSE(is_published(host_metric("blocked_connection")));
    CHECK(is_published(host_metric("current_connection.max")));
  }

  SECTION("switching from AGGREGATE_MAX to AGGREGATE_SUM republishes the sums")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, addr);
    REQUIRE_FALSE(is_published(host_metric("total_connection")));

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_SUM;
    open_and_close_connection(txn, addr);

    CHECK(is_published(host_metric("current_connection")));
    CHECK(is_published(host_metric("total_connection")));
    CHECK(is_published(host_metric("blocked_connection")));
  }

  SECTION("switching back to AGGREGATE_GROUP republishes the per group metrics")
  {
    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, addr);
    REQUIRE_FALSE(is_published(current_group));

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_GROUP;
    open_and_close_connection(txn, addr);

    CHECK(is_published(current_group));
    CHECK(is_published(host_metric("current_connection")));
  }

  SECTION("one hostname's groups do not unlist each other's aggregate")
  {
    // metric_aggregate is overridable, so two mappings to one hostname can disagree. Both groups
    // share the hostname's aggregate names, so a group that does not want them must stop
    // contributing rather than unlist a name the other one is still publishing.
    IpEndpoint other;
    REQUIRE(ats_ip_pton("10.9.8.5:443", &other) == 0);

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_SUM;
    open_and_close_connection(txn, addr);
    REQUIRE(is_published(host_metric("current_connection")));

    txn.metric_aggregate = ConnectionTracker::AGGREGATE_MAX;
    open_and_close_connection(txn, other);

    CHECK(is_published(host_metric("current_connection")));
    CHECK(is_published(host_metric("current_connection.max")));
  }

  SECTION("a group with no aggregate keeps its own metrics whatever the setting")
  {
    // Only MATCH_BOTH yields a hostname to gather under, so a MATCH_PORT group has no aggregate.
    // Suppressing it would report nothing at all for that upstream.
    txn.server_match = ConnectionTracker::MATCH_PORT;

    IpEndpoint port_addr;
    REQUIRE(ats_ip_pton("10.9.8.6:80", &port_addr) == 0);

    for (auto level : {ConnectionTracker::AGGREGATE_MAX, ConnectionTracker::AGGREGATE_SUM}) {
      txn.metric_aggregate = level;
      open_and_close_connection(txn, port_addr);
      CHECK(is_published("proxy.process.http.per_server.current_connection.10.9.8.6:80"));
    }
  }
}

TEST_CASE("ConnectionTracker keeps a group that a transaction did not reserve yet", "[libinknet][ConnectionTracker]")
{
  auto &txn          = test_config();
  txn.server_match   = ConnectionTracker::MATCH_IP;
  txn.metric_enabled = 0;

  IpEndpoint addr;
  REQUIRE(ats_ip_pton("10.9.8.6:443", &addr) == 0);

  auto first = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  first.reserve();
  auto connection = first.drop();

  auto second = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  connection->release();
  connection.reset();
  CHECK(second.reserve() == 1);

  auto third = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  CHECK(third.reserve() == 2);

  third.drop()->release();
  second.drop()->release();
}

TEST_CASE("ConnectionTracker reserves on the group that replaced an erased group", "[libinknet][ConnectionTracker]")
{
  auto &txn          = test_config();
  txn.server_match   = ConnectionTracker::MATCH_IP;
  txn.metric_enabled = 0;

  IpEndpoint addr;
  REQUIRE(ats_ip_pton("10.9.8.7:443", &addr) == 0);

  auto first = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  first.reserve();
  auto connection = first.drop();

  auto second = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  connection->release();
  connection.reset();

  auto third = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  CHECK(third.reserve() == 1);
  CHECK(second.reserve() == 2);

  auto third_group  = third.drop();
  auto second_group = second.drop();
  CHECK(second_group.get() == third_group.get());

  third_group->release();
  second_group->release();
}

TEST_CASE("ConnectionTracker keeps the replacement group when a late release runs", "[libinknet][ConnectionTracker]")
{
  auto &txn          = test_config();
  txn.server_match   = ConnectionTracker::MATCH_IP;
  txn.metric_enabled = 0;

  IpEndpoint addr;
  REQUIRE(ats_ip_pton("10.9.7.1:443", &addr) == 0);

  auto x = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  x.reserve();
  auto g1    = x.drop();
  g1->_count = 0; // X decremented the count and did not take the table lock yet.

  auto b = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  CHECK(b.reserve() == 1);
  b.drop()->release();

  auto c = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  CHECK(c.reserve() == 1);
  auto g2 = c.drop();

  g1->_count = 1; // The release of X, from the same decrement to zero.
  g1->release();

  auto d = ConnectionTracker::obtain_outbound(txn, FQDN, addr);
  CHECK(d.reserve() == 2);
  auto g3 = d.drop();
  CHECK(g3.get() == g2.get());

  g3->release();
  g2->release();
}

TEST_CASE("Connection tracker client exempt list", "[libinknet][ConnectionTracker]")
{
  test_config();

  IpEndpoint addr_in;
  IpEndpoint addr_out;
  REQUIRE(ats_ip_pton("192.168.1.100", &addr_in) == 0);
  REQUIRE(ats_ip_pton("10.0.0.1", &addr_out) == 0);

  ConnectionTracker::clear_client_exempt_list();
  CHECK_FALSE(ConnectionTracker::is_client_exempt(addr_in));
  CHECK_FALSE(ConnectionTracker::is_client_exempt(addr_out));

  swoc::IPRange range;
  REQUIRE(range.load("192.168.1.0/24"));
  ConnectionTracker::add_client_exempt_range(range);

  CHECK(ConnectionTracker::is_client_exempt(addr_in));
  CHECK_FALSE(ConnectionTracker::is_client_exempt(addr_out));

  ConnectionTracker::remove_client_exempt_range(range);
  CHECK_FALSE(ConnectionTracker::is_client_exempt(addr_in));

  swoc::IPRangeSet range_set;
  range_set.mark(range);
  ConnectionTracker::set_client_exempt_list(range_set);
  CHECK(ConnectionTracker::is_client_exempt(addr_in));

  ConnectionTracker::clear_client_exempt_list();
  CHECK_FALSE(ConnectionTracker::is_client_exempt(addr_in));
}

TEST_CASE("Connection tracker client exempt list remove covering range", "[libinknet][ConnectionTracker]")
{
#if defined(TS_TEST_EXTERNAL_LIBSWOC)
  // The erase fix is in lib/swoc/include/swoc/DiscreteRange.h, which this build does not use.
  SKIP("built against an external libswoc, which may not have the DiscreteSpace::erase fix");
#endif
  test_config();

  IpEndpoint covered;
  IpEndpoint above;
  REQUIRE(ats_ip_pton("192.168.1.100", &covered) == 0);
  REQUIRE(ats_ip_pton("192.168.2.1", &above) == 0);

  ConnectionTracker::clear_client_exempt_list();
  swoc::IPRange host;
  REQUIRE(host.load("192.168.1.100"));
  CHECK(ConnectionTracker::add_client_exempt_range(host));
  swoc::IPRange other;
  REQUIRE(other.load("192.168.2.1"));
  CHECK(ConnectionTracker::add_client_exempt_range(other));
  REQUIRE(ConnectionTracker::is_client_exempt(covered));
  REQUIRE(ConnectionTracker::is_client_exempt(above));

  // Removing a network that starts below every entry un-exempts the entry it covers and
  // leaves the entry above it.
  swoc::IPRange net;
  REQUIRE(net.load("192.168.1.0/24"));
  CHECK(ConnectionTracker::remove_client_exempt_range(net));
  CHECK_FALSE(ConnectionTracker::is_client_exempt(covered));
  CHECK(ConnectionTracker::is_client_exempt(above));

  ConnectionTracker::clear_client_exempt_list();
}
