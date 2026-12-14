/** @file

  Catch based unit tests for origin certificate verification, exercised
  through the public inknet boundary, sslNetProcessor.connect_re(), against
  an in-process TLS server.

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

#include "iocore/net/NetVConnection.h"
#include "iocore/net/YamlSNIConfig.h"

#include "ConnectClient.h"
#include "TLSTestServer.h"

#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
}

#include <string_view>

namespace
{
using inknet_test::ConnectClient;
using inknet_test::ConnectResult;
using inknet_test::handshake_active_timeout;
using inknet_test::TLSTestServer;

// 127.0.0.1, the address the test server listens on.
constexpr std::string_view loopback_v4{"\x7f\x00\x00\x01", 4};

// 127.0.0.2, an address the test server does not listen on.
constexpr std::string_view other_loopback_v4{"\x7f\x00\x00\x02", 4};

// ::ffff:127.0.0.1, the 16-octet IPv4-mapped form of 127.0.0.1.
constexpr std::string_view loopback_v4_mapped{"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\x7f\x00\x00\x01", 16};

// For a certificate without a subjectAltName.
constexpr std::string_view no_ip_san{};

// The client's timeout comes before the server's, so that a stalled handshake is reported as a timeout and not as the
// rejection that the server's disconnect would look like.
static_assert(handshake_active_timeout < inknet_test::server_wait_timeout);

// Connects without SNI, checking only the server's name, and acting on a mismatch according to policy.
ConnectResult connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy);

// The mapped address keeps v4's port.
swoc::IPEndpoint make_ipv4_mapped(sockaddr const *v4);

// Whether an IPv6 socket can connect to an IPv4-mapped address here. Some hosts disable IPv6 or mapped addresses, and
// there a mapped-destination case would fail on the connect before verification is reached.
bool can_connect_ipv4_mapped();

} // namespace

// Each rejection case has a permissive twin with the same certificate and destination. The twin's handshake completes,
// so the enforced rejection does not come from a TLS setup that cannot complete a handshake. The enforced control
// accepts a self-signed certificate whose name matches, so the rejection does not come from chain trust either.

TEST_CASE("Name verification without SNI completes the handshake for a common name matching the destination address")
{
  TLSTestServer server{"127.0.0.1", no_ip_san};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI completes the handshake for an IP SAN matching the destination address")
{
  TLSTestServer server{"unrelated.example", loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI completes the handshake for an IPv4 IP SAN matching an IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI rejects an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.wait_for_handshake_attempt());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI rejects an IPv4-mapped IPv6 IP SAN for an IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.wait_for_handshake_attempt());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IPv4-mapped IPv6 IP SAN for an "
          "IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

namespace
{
ConnectResult
connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy)
{
  auto *client                        = new ConnectClient(destination);
  client->opts.verifyServerPolicy     = policy;
  client->opts.verifyServerProperties = YamlSNIConfig::Property::NAME_MASK;
  return client->connect();
}

swoc::IPEndpoint
make_ipv4_mapped(sockaddr const *v4)
{
  swoc::IPSrv const srv{v4};

  return swoc::IPEndpoint{
    swoc::IPSrv{swoc::IP6Addr{srv.addr().ip4()}, srv.host_order_port()}
  };
}

bool
can_connect_ipv4_mapped()
{
  ats_scoped_fd listener{socket(AF_INET, SOCK_STREAM, 0)};
  if (!listener.isValid()) {
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len        = sizeof(addr);
  if (bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(listener, 1) != 0 ||
      getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
    return false;
  }

  swoc::IPEndpoint const mapped = make_ipv4_mapped(reinterpret_cast<sockaddr const *>(&addr));
  ats_scoped_fd          client{socket(AF_INET6, SOCK_STREAM, 0)};

  return client.isValid() && connect(client, &mapped.sa, sizeof(sockaddr_in6)) == 0;
}
} // namespace
