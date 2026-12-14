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
#include "iocore/net/SSLSNIConfig.h"
#include "iocore/net/TLSOriginIdentity.h"
#include "iocore/net/YamlSNIConfig.h"

#include "../P_SSLConfig.h"
#include "ConnectClient.h"
#include "TLSTestServer.h"

#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>
#include <records/RecCore.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
}

#include <string>
#include <string_view>

#define _STR(s)  #s
#define _XSTR(s) _STR(s)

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
  std::string_view      sni;                                     // The connection's SNI, or empty to send none.
  YamlSNIConfig::Policy policy{YamlSNIConfig::Policy::ENFORCED}; // How the connection's handshake acts on a mismatch.
};

// Connects under a name check as connection sets it up, and reports whether the established connection may carry a
// request whose own connection would verify identity under txn_policy.
bool may_carry_after_name_check(sockaddr const *destination, TLSOriginIdentity const &identity, YamlSNIConfig::Policy txn_policy,
                                ConnectionSettings const &connection = {});

// The mapped address keeps v4's port.
swoc::IPEndpoint make_ipv4_mapped(sockaddr const *v4);

// Whether an IPv6 socket can connect to an IPv4-mapped address here. Some hosts disable IPv6 or mapped addresses, and
// there a mapped-destination case would fail on the connect before verification is reached.
bool can_connect_ipv4_mapped();

// Sets the global origin verification policy, as a change to proxy.config.ssl.client.verify.server.policy does at
// runtime, and restores the previous policy when the test ends, even when a REQUIRE ends it early.
class ScopedGlobalPolicy
{
public:
  explicit ScopedGlobalPolicy(YamlSNIConfig::Policy policy);
  ~ScopedGlobalPolicy();

  ScopedGlobalPolicy(ScopedGlobalPolicy const &)            = delete;
  ScopedGlobalPolicy &operator=(ScopedGlobalPolicy const &) = delete;

private:
  SSLConfigParams      *_params;   // Held from SSLConfig::acquire() until restored.
  YamlSNIConfig::Policy _previous; // The policy in effect before the test.
};

// Loads the SNI configuration in a file for the test, as a reload of sni.yaml does, and restores the previous
// configuration when the test ends, even when a REQUIRE ends it early.
class ScopedSNIConfig
{
public:
  explicit ScopedSNIConfig(char const *filename);
  ~ScopedSNIConfig();

  ScopedSNIConfig(ScopedSNIConfig const &)            = delete;
  ScopedSNIConfig &operator=(ScopedSNIConfig const &) = delete;

private:
  std::string _previous; // The configuration file in effect before the test.
};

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
    {"no SNI, the connection's address",                                        "",                  nullptr,         MAY_CARRY    },
    {"no SNI, a different address",                                             "",                  "127.0.0.2",     MAY_NOT_CARRY},
    {"no SNI, the IPv4-mapped form of the connection's address",                "",                  "::ffff:7f00:1", MAY_CARRY    },
    {"an SNI the certificate lacks",                                            "origin.example",    nullptr,         MAY_NOT_CARRY},
    {"an SNI the certificate's common name holds",                              "unrelated.example", nullptr,         MAY_CARRY    },
    {"an IP-literal SNI, which is never sent, the connection's address",        "127.0.0.1",         nullptr,         MAY_CARRY    },
    {"a short-form IPv4 SNI, which is never sent, the connection's address",    "127.1",             nullptr,         MAY_CARRY    },
    {"a single-number IPv4 SNI, which is never sent, the connection's address", "2130706433",        nullptr,         MAY_CARRY    },
    {"an IPv6-literal SNI, which is never sent, the connection's address",      "::1",               nullptr,         MAY_CARRY    },
  }));
  CAPTURE(test.description, test.sni, test.address);

  TLSTestServer          server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint const destination =
    test.address != nullptr ? swoc::IPEndpoint{std::string_view{test.address}} : swoc::IPEndpoint{server.get_addr()};

  CHECK(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection(test.sni, &destination.sa),
                                   YamlSNIConfig::Policy::ENFORCED) == test.may_carry);
}

TEST_CASE("An origin identity keeps its address after the caller reuses the storage it was made from")
{
  TLSTestServer    server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint address{server.get_addr()};
  auto const       identity = TLSOriginIdentity::of_connection("", &address.sa);

  address = swoc::IPEndpoint{"127.0.0.2"};

  CHECK(may_carry_after_name_check(server.get_addr(), identity, YamlSNIConfig::Policy::ENFORCED));
}

TEST_CASE("An origin connection verified by a name may not carry a request for its address when no IP SAN holds it")
{
  TLSTestServer server{"origin.example", no_ip_san};

  CHECK_FALSE(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                         YamlSNIConfig::Policy::ENFORCED, {"origin.example"}));
}

// The handshake also accepts the text of the address as a name, for certificates that predate IP SANs, so reuse must too.
TEST_CASE("An origin connection may carry a request for its address when the certificate's common name is the address")
{
  TLSTestServer server{"127.0.0.1", no_ip_san};

  CHECK(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                   YamlSNIConfig::Policy::ENFORCED));
}

TEST_CASE("An origin connection may carry any request whose own connection would not verify the server")
{
  TLSTestServer          server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint const other_address{"127.0.0.2"};

  CHECK(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", &other_address.sa),
                                   YamlSNIConfig::Policy::DISABLED));
}

TEST_CASE("An origin connection may carry a request whose own connection would continue past a mismatch")
{
  TLSTestServer          server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint const other_address{"127.0.0.2"};

  CHECK(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", &other_address.sa),
                                   YamlSNIConfig::Policy::PERMISSIVE));
}

TEST_CASE("An origin connection whose own handshake did not enforce may not carry a request whose connection would")
{
  TLSTestServer server{"unrelated.example", loopback_v4};

  CHECK_FALSE(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                         YamlSNIConfig::Policy::ENFORCED, {{}, YamlSNIConfig::Policy::PERMISSIVE}));
}

TEST_CASE("A request without a policy override is held to the global policy")
{
  ScopedGlobalPolicy const global{YamlSNIConfig::Policy::ENFORCED};
  TLSTestServer            server{"unrelated.example", loopback_v4};

  CHECK_FALSE(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                         YamlSNIConfig::Policy::UNSET, {{}, YamlSNIConfig::Policy::PERMISSIVE}));
}

TEST_CASE("A request without a policy override is held to its next hop's policy")
{
  ScopedGlobalPolicy const global{YamlSNIConfig::Policy::ENFORCED};
  ScopedSNIConfig const    sni{_XSTR(LIBINKNET_UNIT_TEST_DIR) "/sni_next_hop_permissive.yaml"};
  TLSTestServer            server{"unrelated.example", loopback_v4};

  CHECK(may_carry_after_name_check(server.get_addr(), TLSOriginIdentity::of_connection("", server.get_addr()),
                                   YamlSNIConfig::Policy::UNSET, {{}, YamlSNIConfig::Policy::PERMISSIVE}));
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
may_carry_after_name_check(sockaddr const *destination, TLSOriginIdentity const &identity, YamlSNIConfig::Policy txn_policy,
                           ConnectionSettings const &connection)
{
  bool         may_carry = false;
  NetVCOptions opts;
  opts.verifyServerPolicy     = connection.policy;
  opts.verifyServerProperties = YamlSNIConfig::Property::NAME_MASK;
  opts.set_sni_servername(connection.sni.data(), connection.sni.size());

  REQUIRE(connect_tls(destination, opts, [&](NetVConnection &vc) {
            may_carry = tls_origin_may_carry(&vc, identity, txn_policy);
          }) == ConnectResult::handshake_completed);
  return may_carry;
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

ScopedGlobalPolicy::ScopedGlobalPolicy(YamlSNIConfig::Policy policy) : _params{SSLConfig::acquire()}
{
  REQUIRE(_params != nullptr);
  _previous                   = _params->verifyServerPolicy;
  _params->verifyServerPolicy = policy;
}

ScopedGlobalPolicy::~ScopedGlobalPolicy()
{
  _params->verifyServerPolicy = _previous;
  SSLConfig::release(_params);
}

ScopedSNIConfig::ScopedSNIConfig(char const *filename)
  : _previous{RecGetRecordStringAlloc("proxy.config.ssl.servername.filename").value_or("")}
{
  RecSetRecordString("proxy.config.ssl.servername.filename", filename, REC_SOURCE_EXPLICIT);
  REQUIRE(SNIConfig::reconfigure() == 1);
}

ScopedSNIConfig::~ScopedSNIConfig()
{
  RecSetRecordString("proxy.config.ssl.servername.filename", _previous.c_str(), REC_SOURCE_EXPLICIT);
  SNIConfig::reconfigure();
}
} // namespace
