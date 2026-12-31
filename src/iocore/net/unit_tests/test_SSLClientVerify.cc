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
#include "iocore/net/TLSOriginIdentity.h"
#include "iocore/net/YamlSNIConfig.h"

#include "ConnectClient.h"
#include "TLSTestServer.h"

#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
}

#include <memory>
#include <string_view>

namespace
{
using inknet_test::connect_tls;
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

constexpr bool MAY_CARRY     = true;  // The connection may carry the request.
constexpr bool MAY_NOT_CARRY = false; // The request needs a connection of its own.

struct MayCarryCase {
  char const      *description; // What the case exercises.
  std::string_view sni;         // The request's outbound SNI.
  char const      *address;     // The request's destination, or nullptr for the address the server listens on.
  bool             may_carry;   // Whether a connection verified by an IP SAN for 127.0.0.1 may carry the request.
};

// The client's timeout comes before the server's, so that a stalled handshake is reported as a timeout and not as the
// rejection that the server's disconnect would look like.
static_assert(handshake_active_timeout < inknet_test::server_wait_timeout);

// Connects without SNI, checking only the server's name, and acting on a mismatch according to policy.
ConnectResult connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy);

// How the test's origin connection is set up.
struct ConnectionSettings {
  std::string_view        sni{};                                          // The connection's SNI, or empty to send none.
  YamlSNIConfig::Policy   policy{YamlSNIConfig::Policy::ENFORCED};        // How the connection's handshake acts on a mismatch.
  YamlSNIConfig::Property properties{YamlSNIConfig::Property::NAME_MASK}; // What the connection's handshake checks.
  char const             *ca_cert_file{nullptr}; // The certificate the connection trusts, or nullptr for the configured default.
};

struct UnprovenCarryCase {
  char const        *description; // What the case exercises.
  ConnectionSettings connection;  // A setup under which a mismatched name does not keep a request off the connection.
};

// Connects with the checks and policy that connection sets up, and reports whether the established connection may carry
// a request for identity.
bool may_carry_after_handshake(sockaddr const *destination, TLSOriginIdentity const &identity,
                               ConnectionSettings const &connection = {});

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

TEST_CASE("An origin connection verified by an IP SAN may carry only a request that would verify the same address")
{
  auto const test = GENERATE(values<MayCarryCase>({
    {"no SNI, the connection's address",                                         "",                  nullptr,         MAY_CARRY    },
    {"no SNI, a different address",                                              "",                  "127.0.0.2",     MAY_NOT_CARRY},
    {"no SNI, the IPv4-mapped form of the connection's address",                 "",                  "::ffff:7f00:1", MAY_CARRY    },
    {"an SNI the certificate lacks",                                             "origin.example",    nullptr,         MAY_NOT_CARRY},
    {"an SNI only the certificate's common name holds, which its SAN overrides", "unrelated.example", nullptr,         MAY_NOT_CARRY},
    {"an IP-literal SNI, which is never sent, the connection's address",         "127.0.0.1",         nullptr,         MAY_CARRY    },
    {"a short-form IPv4 SNI, which is never sent, the connection's address",     "127.1",             nullptr,         MAY_CARRY    },
    {"a single-number IPv4 SNI, which is never sent, the connection's address",  "2130706433",        nullptr,         MAY_CARRY    },
    {"an IPv6-literal SNI, which is never sent, the connection's address",       "::1",               nullptr,         MAY_CARRY    },
  }));
  CAPTURE(test.description, test.sni, test.address);

  TLSTestServer          server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint const destination =
    test.address != nullptr ? swoc::IPEndpoint{std::string_view{test.address}} : swoc::IPEndpoint{server.get_addr()};

  CHECK(may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection(test.sni, &destination.sa)) ==
        test.may_carry);
}

TEST_CASE("An origin identity keeps its address after the caller reuses the storage it was made from")
{
  TLSTestServer    server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint address{server.get_addr()};
  auto const       identity = TLSOriginIdentity::of_connection("", &address.sa);

  address = swoc::IPEndpoint{"127.0.0.2"};

  CHECK(may_carry_after_handshake(server.get_addr(), identity));
}

TEST_CASE("An origin connection verified by a name may not carry a request for its address when no IP SAN holds it")
{
  TLSTestServer server{"origin.example", no_ip_san};

  CHECK_FALSE(may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                        {.sni = "origin.example"}));
}

TEST_CASE("An origin connection may carry a request for its SNI when the certificate's common name holds it and no SAN "
          "overrides it")
{
  TLSTestServer server{"origin.example", no_ip_san};

  CHECK(may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection("origin.example", server.get_addr()),
                                  {.sni = "origin.example"}));
}

// The handshake also accepts the text of the address as a name, for certificates that predate IP SANs, so reuse must too.
TEST_CASE("An origin connection may carry a request for its address when the certificate's common name is the address")
{
  TLSTestServer server{"127.0.0.1", no_ip_san};

  CHECK(may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr())));
}

TEST_CASE("An origin connection that does not hold a mismatched name against its server may carry a request its "
          "certificate does not prove")
{
  auto const test = GENERATE(values<UnprovenCarryCase>({
    {"no verification",                  {.policy = YamlSNIConfig::Policy::DISABLED}  },
    {"a permissive name check",          {.policy = YamlSNIConfig::Policy::PERMISSIVE}},
    {"an enforced policy checking none", {.properties = YamlSNIConfig::Property::NONE}},
  }));
  CAPTURE(test.description);

  TLSTestServer          server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint const other_address{"127.0.0.2"};

  CHECK(may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection("", &other_address.sa), test.connection));
}

TEST_CASE("An origin connection that checks only its server's signature may carry a request for a name its trusted "
          "certificate lacks")
{
  TLSTestServer server{"unrelated.example", loopback_v4};

  CHECK(
    may_carry_after_handshake(server.get_addr(), TLSOriginIdentity::of_connection("origin.example", server.get_addr()),
                              {.properties = YamlSNIConfig::Property::SIGNATURE_MASK, .ca_cert_file = server.create_cert_file()}));
}

namespace
{
ConnectResult
connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy)
{
  NetVCOptions opts;
  opts.verifyServerPolicy     = policy;
  opts.verifyServerProperties = YamlSNIConfig::Property::NAME_MASK;
  return connect_tls(destination, opts);
}

bool
may_carry_after_handshake(sockaddr const *destination, TLSOriginIdentity const &identity, ConnectionSettings const &connection)
{
  // The callback owns what it touches, because after a timed_out result it may still run on the event thread.
  auto         may_carry = std::make_shared<bool>(false);
  NetVCOptions opts;
  opts.verifyServerPolicy      = connection.policy;
  opts.verifyServerProperties  = connection.properties;
  opts.ssl_client_ca_cert_name = connection.ca_cert_file;
  opts.set_sni_servername(connection.sni.data(), connection.sni.size());

  REQUIRE(connect_tls(destination, opts, [may_carry, identity](NetVConnection &vc) {
            *may_carry = tls_origin_may_carry(&vc, identity);
          }) == ConnectResult::handshake_completed);
  return *may_carry;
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
