/** @file

  Unit tests for QUICPeerWakeTable.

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

#include "../P_QUICPeerWakeTable.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <string_view>
#include <vector>

namespace
{
// A peer address and port, as a connection's datagrams come from.
IpEndpoint
peer(char const *addr, in_port_t port)
{
  IpEndpoint endpoint;
  REQUIRE(ats_ip_pton(std::string_view{addr}, &endpoint.sa) == 0);
  endpoint.network_order_port() = htons(port);
  return endpoint;
}

// The members take_woken() returns, sorted so that a test can compare them with a list.
std::vector<QUICPeerWakeTable::Member>
woken(QUICPeerWakeTable &table)
{
  std::vector<QUICPeerWakeTable::Member> members;
  table.take_woken(members);
  std::sort(members.begin(), members.end());
  return members;
}

std::vector<QUICPeerWakeTable::Member>
sorted(std::vector<QUICPeerWakeTable::Member> members)
{
  std::sort(members.begin(), members.end());
  return members;
}

} // namespace

TEST_CASE("QUICPeerWakeTable wakes the connections whose peers sent datagrams", "[quic][wake]")
{
  // The connections, which the cases below name by their index, because a generated case outlives the run that made it.
  enum Connection { A, B, C, D, N_CONNECTIONS };
  QUICPeerWakeTable table;
  int               connections[N_CONNECTIONS] = {};

  table.add(peer("192.0.2.1", 4433), &connections[A]);
  table.add(peer("192.0.2.2", 4433), &connections[B]);
  table.add(peer("192.0.2.1", 5555), &connections[C]); // the same address as A, from another port
  table.add(peer("2001:db8::1", 4433), &connections[D]);

  struct PeerCase {
    char const             *description; ///< What the case exercises.
    IpEndpoint              sender;      ///< Where the recorded datagram came from.
    std::vector<Connection> expected;    ///< The connections to wake for it.
  };

  auto const test = GENERATE(values<PeerCase>({
    {"only the connection of the recorded peer",          peer("192.0.2.2",    4433), {B}},
    {"the port tells connections from one address apart", peer("192.0.2.1",    5555), {C}},
    {"an IPv6 peer",                                      peer("2001:db8::1",  4433), {D}},
    {"a peer no connection has wakes nothing",            peer("198.51.100.7", 4433), {} },
  }));
  CAPTURE(test.description);

  std::vector<QUICPeerWakeTable::Member> expected;
  for (Connection connection : test.expected) {
    expected.push_back(&connections[connection]);
  }

  table.record(test.sender);
  CHECK(woken(table) == sorted(expected));
}

TEST_CASE("QUICPeerWakeTable keeps track of what was recorded and who is in it", "[quic][wake]")
{
  QUICPeerWakeTable table;
  int               a = 0, b = 0;

  table.add(peer("192.0.2.1", 4433), &a);
  table.add(peer("192.0.2.2", 4433), &b);

  SECTION("a peer recorded again after another peer wakes its connection once")
  {
    table.record(peer("192.0.2.1", 4433));
    table.record(peer("192.0.2.2", 4433));
    table.record(peer("192.0.2.1", 4433));
    CHECK(woken(table) == sorted({&a, &b}));
  }

  SECTION("waking forgets the recorded peers")
  {
    table.record(peer("192.0.2.1", 4433));
    CHECK(woken(table) == sorted({&a}));
    CHECK(woken(table).empty());
  }

  SECTION("a removed connection is not woken")
  {
    table.remove(&a);
    table.record(peer("192.0.2.1", 4433));
    table.record(peer("192.0.2.2", 4433));
    CHECK(woken(table) == sorted({&b}));
  }

  SECTION("removing a connection that is not in the table changes nothing")
  {
    int other = 0;
    table.remove(&other);
    table.record(peer("192.0.2.1", 4433));
    CHECK(woken(table) == sorted({&a}));
  }

  SECTION("adding a connection twice keeps one entry")
  {
    table.add(peer("192.0.2.1", 4433), &a);
    table.record(peer("192.0.2.1", 4433));
    CHECK(woken(table) == sorted({&a}));

    table.remove(&a);
    table.record(peer("192.0.2.1", 4433));
    CHECK(woken(table).empty());
  }
}

TEST_CASE("QUICPeerWakeTable wakes every connection that shares a peer", "[quic][wake]")
{
  QUICPeerWakeTable table;
  int               a = 0, b = 0;

  table.add(peer("192.0.2.1", 4433), &a);
  table.add(peer("192.0.2.1", 4433), &b);

  table.record(peer("192.0.2.1", 4433));
  CHECK(woken(table) == sorted({&a, &b}));

  // Removing one leaves the other on the shared peer.
  table.remove(&a);
  table.record(peer("192.0.2.1", 4433));
  CHECK(woken(table) == sorted({&b}));
}

TEST_CASE("QUICPeerWakeTable wakes only the connections of recorded peers however many peers came", "[quic][wake]")
{
  QUICPeerWakeTable table;
  int               a = 0, b = 0;

  table.add(peer("192.0.2.1", 4433), &a);
  table.add(peer("192.0.2.2", 4433), &b);

  // Many more peers than one OpenSSL read takes in, with a's among them and b's not.
  for (in_port_t port = 10000; port < 10200; ++port) {
    table.record(peer("198.51.100.7", port));
  }
  table.record(peer("192.0.2.1", 4433));
  CHECK(woken(table) == sorted({&a}));
}
