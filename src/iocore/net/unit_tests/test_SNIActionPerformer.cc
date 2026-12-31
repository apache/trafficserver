/** @file

  Catch based unit tests for the SNI actions that act on the connection.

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

#ifndef LIBINKNET_UNIT_TEST_DIR
#error please set LIBINKNET_UNIT_TEST_DIR
#endif

#define _STR(s)  #s
#define _XSTR(s) _STR(s)

#include "../SNIActionPerformer.h"
#include "../P_SSLNetVConnection.h"
#include "../P_SSLUtils.h"
#include "../P_UnixNetVConnection.h"
#include "iocore/net/TLSALPNSupport.h"
#include "iocore/net/TLSSNISupport.h"
#include "iocore/net/TLSTunnelSupport.h"
#include "proxy/IPAllow.h"
#include "records/RecHttp.h"
#include "tscore/ink_inet.h"

#if TS_USE_QUIC == 1
#include "../P_QUICNetVConnection.h"
#endif

#if TS_USE_QUIC == 1
#include "iocore/net/quic/QUICGlobals.h"
#endif

#if TS_USE_QUIC == 1 && TS_HAS_OPENSSL_QUIC
#include "iocore/net/quic/QUICConfig.h"
#endif

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#if TS_USE_QUIC == 1
// The look-alike connections below model QUICNetVConnection, so QUICNetVConnection must keep this shape.
static_assert(std::is_convertible_v<QUICNetVConnection *, TLSSNISupport *>);
static_assert(std::is_convertible_v<QUICNetVConnection *, NetVConnection *>);
static_assert(!std::is_base_of_v<SSLNetVConnection, QUICNetVConnection>);
static_assert(!std::is_base_of_v<TLSTunnelSupport, QUICNetVConnection>);
#endif

namespace
{
IpEndpoint
make_endpoint(const char *ip)
{
  IpEndpoint ep;

  REQUIRE(ats_ip_pton(ip, &ep) == 0);
  return ep;
}

// Like QUICNetVConnection, a connection that attaches itself and binds TLSSNISupport and ALPNSupport but is
// not an SSLNetVConnection.
class NonSSLNetVConnection : public UnixNetVConnection, public ALPNSupport, public TLSSNISupport
{
public:
  void
  set_peer(const char *ip)
  {
    IpEndpoint ep = make_endpoint(ip);

    set_remote_addr(&ep.sa);
    got_remote_addr = true;
  }

  void
  set_local(const char *ip, in_port_t port)
  {
    local_addr                       = make_endpoint(ip);
    ats_ip_port_cast(&local_addr.sa) = htons(port);
    got_local_addr                   = true;
  }

  void
  bind_to(SSL *ssl)
  {
    NetVCAttach(ssl, this);
    ALPNSupport::bind(ssl, this);
    TLSSNISupport::bind(ssl, this);
  }

protected:
  in_port_t
  _get_local_port() override
  {
    return 443;
  }
};

// The same, but also binding TLSTunnelSupport, which is all TunnelDestination needs to route a connection.
class NonSSLTunnelNetVConnection : public NonSSLNetVConnection, public TLSTunnelSupport
{
public:
  void
  bind_to(SSL *ssl)
  {
    NonSSLNetVConnection::bind_to(ssl);
    TLSTunnelSupport::bind(ssl, this);
  }
};

class PeerSSLNetVConnection : public SSLNetVConnection
{
public:
  void
  set_peer(const char *ip)
  {
    IpEndpoint ep = make_endpoint(ip);

    set_remote_addr(&ep.sa);
    got_remote_addr = true;
  }

  // What _bindSSLObject() binds for the slots the actions read.
  void
  bind_to(SSL *ssl)
  {
    this->ssl = ssl;
    NetVCAttach(ssl, this);
    TLSBasicSupport::bind(ssl, this);
    ALPNSupport::bind(ssl, this);
    TLSSNISupport::bind(ssl, this);
    TLSTunnelSupport::bind(ssl, this);
  }

  // The SSL object belongs to the test.
  ~PeerSSLNetVConnection() override { this->ssl = nullptr; }
};

struct SSLDeleter {
  void
  operator()(SSL *ssl) const
  {
    SSL_free(ssl);
  }
};

struct SSLCtxDeleter {
  void
  operator()(SSL_CTX *ctx) const
  {
    SSL_CTX_free(ctx);
  }
};

// Declare the connection before this, so the connection outlives the SSL object that points at it.
class SSLObject
{
public:
  SSLObject()
  {
    _ctx.reset(SSL_CTX_new(TLS_server_method()));
    REQUIRE(_ctx != nullptr);
    _ssl.reset(SSL_new(_ctx.get()));
    REQUIRE(_ssl != nullptr);
  }

  SSL *
  get() const
  {
    return _ssl.get();
  }

  SSL &
  operator*() const
  {
    return *_ssl;
  }

private:
  std::unique_ptr<SSL_CTX, SSLCtxDeleter> _ctx;
  std::unique_ptr<SSL, SSLDeleter>        _ssl;
};

// IpAllow::subjects is process-wide; set it for one test and put it back afterwards.
class ScopedAclSubjects
{
public:
  ScopedAclSubjects(std::initializer_list<uint8_t> subjects) : ScopedAclSubjects(std::vector<uint8_t>(subjects)) {}

  explicit ScopedAclSubjects(std::vector<uint8_t> const &subjects)
  {
    REQUIRE(subjects.size() <= IpAllow::Subject::MAX_SUBJECTS);
    std::copy(std::begin(IpAllow::subjects), std::end(IpAllow::subjects), std::begin(_saved));
    std::fill(std::begin(IpAllow::subjects), std::end(IpAllow::subjects), IpAllow::Subject::MAX_SUBJECTS);
    std::copy(subjects.begin(), subjects.end(), std::begin(IpAllow::subjects));
  }

  ~ScopedAclSubjects() { std::copy(std::begin(_saved), std::end(_saved), std::begin(IpAllow::subjects)); }

private:
  uint8_t _saved[IpAllow::Subject::MAX_SUBJECTS];
};

const std::string         server_name{"allowed.example.com"};
const ActionItem::Context no_context{};

// TunnelDestination keeps a reference to its ALPN list, so the list has to outlive the action.
const std::vector<int> no_alpn{};

const std::string ca_dir{_XSTR(LIBINKNET_UNIT_TEST_DIR) "/../../../../tests/uranium_tests/tls/ssl"};
const std::string ca_file{ca_dir + "/signer.pem"};
} // end anonymous namespace

namespace
{
constexpr int ALLOWED = SSL_TLSEXT_ERR_OK;          ///< SNI_IpAllow lets the handshake go on.
constexpr int DENIED  = SSL_TLSEXT_ERR_ALERT_FATAL; ///< SNI_IpAllow ends the handshake.

// The PROXY protocol setting of the port that the connection came in on.
struct PortSetting {
  bool proxy_protocol; ///< Whether the port reads a PROXY header, as pp does.
  bool copies_source;  ///< Whether the port copies the PROXY source as the peer, as pp-clnt does.
};

constexpr PortSetting PLAIN_PORT{false, false}; ///< No pp: the port reads no PROXY header.
constexpr PortSetting PP_PORT{true, false};     ///< pp: the port reads the PROXY header and keeps the peer.
constexpr PortSetting PP_CLNT_PORT{true, true}; ///< pp with pp-clnt: the port copies the PROXY source as the peer.

// proxy.config.acl.subjects settings. SNI_IpAllow tries the subjects in this order.
const std::vector<uint8_t> peer_only{IpAllow::Subject::PEER};
const std::vector<uint8_t> proxy_only{IpAllow::Subject::PROXY};
const std::vector<uint8_t> proxy_peer{IpAllow::Subject::PROXY, IpAllow::Subject::PEER};
const std::vector<uint8_t> peer_proxy{IpAllow::Subject::PEER, IpAllow::Subject::PROXY};

// No PROXY header.
const ProxyProtocol no_header{};

// A PROXY v2 header without addresses.
const ProxyProtocol addressless_v2{ProxyProtocolVersion::V2, AF_UNSPEC, IpEndpoint{}, IpEndpoint{}};

// A PROXY v1 header from @a source.
ProxyProtocol
v1_from(const char *source)
{
  return ProxyProtocol{ProxyProtocolVersion::V1, AF_INET, make_endpoint(source), make_endpoint("192.0.2.100")};
}

struct IpAllowCase {
  char const          *description; ///< What the case exercises.
  std::vector<uint8_t> subjects;    ///< The ACL subjects, in the order SNI_IpAllow tries them.
  PortSetting          port;        ///< The PROXY protocol setting of the port.
  char const          *peer;        ///< The peer address.
  ProxyProtocol        header;      ///< The PROXY header on the connection.
  int                  result;      ///< What SNI_IpAllow returns.
};
} // end anonymous namespace

// Each row runs on a look-alike that, like QUICNetVConnection, is not an SSLNetVConnection, and on an
// SSLNetVConnection; both must give the same result.
TEMPLATE_TEST_CASE("SNI_IpAllow checks the address that the ACL subjects name or else the peer", "[sni][ip_allow]",
                   NonSSLNetVConnection, PeerSSLNetVConnection)
{
  auto const test = GENERATE(values<IpAllowCase>({
    {"PEER, IPv4 peer in the list",                  peer_only,  PLAIN_PORT,   "10.1.2.3",      no_header,            ALLOWED},
    {"PEER, IPv4 peer outside the list",             peer_only,  PLAIN_PORT,   "10.2.0.1",      no_header,            DENIED },
    {"PEER, IPv6 peer in the list",                  peer_only,  PLAIN_PORT,   "2001:db8:1::5", no_header,            ALLOWED},
    {"PEER, IPv6 peer outside the list",             peer_only,  PLAIN_PORT,   "2001:db8:2::5", no_header,            DENIED },
    {"PEER, pp, only the source in the list",        peer_only,  PP_PORT,      "192.0.2.1",     v1_from("10.1.2.3"),  DENIED },
    {"PEER, pp, only the peer in the list",          peer_only,  PP_PORT,      "10.1.2.3",      v1_from("192.0.2.9"), ALLOWED},
    {"PEER, pp-clnt, only the source in the list",   peer_only,  PP_CLNT_PORT, "192.0.2.1",     v1_from("10.1.2.3"),  ALLOWED},
    {"PEER, pp-clnt, only the peer in the list",     peer_only,  PP_CLNT_PORT, "10.1.2.3",      v1_from("192.0.2.9"), DENIED },
    {"PROXY,PEER, only the source in the list",      proxy_peer, PP_PORT,      "192.0.2.1",     v1_from("10.1.2.3"),  ALLOWED},
    {"PROXY,PEER, only the peer in the list",        proxy_peer, PP_PORT,      "10.1.2.3",      v1_from("192.0.2.9"), DENIED },
    {"PEER,PROXY, only the source in the list",      peer_proxy, PP_PORT,      "192.0.2.1",     v1_from("10.1.2.3"),  DENIED },
    {"PEER,PROXY, only the peer in the list",        peer_proxy, PP_PORT,      "10.1.2.3",      v1_from("192.0.2.9"), ALLOWED},
    {"PROXY, no header, peer in the list",           proxy_only, PLAIN_PORT,   "10.1.2.3",      no_header,            ALLOWED},
    {"PROXY, no header, peer outside the list",      proxy_only, PLAIN_PORT,   "10.2.0.1",      no_header,            DENIED },
    {"PROXY, addressless v2, peer in the list",      proxy_only, PP_PORT,      "10.1.2.3",      addressless_v2,       ALLOWED},
    {"PROXY, addressless v2, peer outside the list", proxy_only, PP_PORT,      "10.2.0.1",      addressless_v2,       DENIED },
  }));
  CAPTURE(test.description, test.peer);

  ScopedAclSubjects subjects{test.subjects};
  std::string       allow_list{"10.1.0.0/16,2001:db8:1::/48"};
  SNI_IpAllow       action{allow_list, server_name};
  auto              vc = std::make_unique<TestType>();
  SSLObject         ssl;

  vc->bind_to(ssl.get());
  vc->set_is_proxy_protocol(test.port.proxy_protocol, test.port.copies_source);
  vc->set_peer(test.peer);
  vc->set_proxy_protocol_info(test.header);
  CHECK(action.SNIAction(*ssl, no_context) == test.result);
}

TEST_CASE("SNI_IpAllow with an empty list needs no connection", "[sni][ip_allow]")
{
  std::string allow_list{""};
  SNI_IpAllow action{allow_list, server_name};
  SSLObject   ssl;

  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
}

TEST_CASE("SNI_IpAllow with a list that cannot be used lets nobody in", "[sni][ip_allow]")
{
  ScopedAclSubjects subjects{IpAllow::Subject::PEER};
  std::string       allow_list{GENERATE("office", "@/nonexistent/addresses.txt")};
  SNI_IpAllow       action{allow_list, server_name};
  SSLObject         ssl;
  int               policy = 0;

  CAPTURE(allow_list);
  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
  CHECK(action.TestClientSNIAction(server_name.c_str(), IpEndpoint{}, policy));
}

TEST_CASE("SNI_IpAllow refuses when it cannot find the connection", "[sni][ip_allow]")
{
  ScopedAclSubjects subjects{IpAllow::Subject::PEER};
  std::string       allow_list{"0.0.0.0/0,::/0"};
  SNI_IpAllow       action{allow_list, server_name};
  SSLObject         ssl;

  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
}

namespace
{
constexpr uint8_t LEVEL_NONE     = 0; ///< verify_client: NONE.
constexpr uint8_t LEVEL_MODERATE = 1; ///< verify_client: MODERATE.
constexpr uint8_t LEVEL_STRICT   = 2; ///< verify_client: STRICT.

constexpr int VERIFY_NONE     = SSL_VERIFY_NONE;                                                            ///< What NONE sets.
constexpr int VERIFY_MODERATE = SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE;                                   ///< What MODERATE sets.
constexpr int VERIFY_STRICT   = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT | SSL_VERIFY_CLIENT_ONCE; ///< What STRICT sets.

constexpr int ASKS_FOR_CERT = SSL_VERIFY_PEER;                                   ///< A default that asks for a client certificate.
constexpr int NEEDS_CERT    = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT; ///< A default that needs one.

// What an entry gives for the CA file or the CA directory when verify_client_ca_certs names none.
const std::string no_ca{};

struct VerifyClientCase {
  char const *description; ///< What the case exercises.
  uint8_t     level;       ///< The entry's verify_client level.
  std::string ca_file;     ///< The entry's CA file from verify_client_ca_certs.
  std::string ca_dir;      ///< The entry's CA directory from verify_client_ca_certs.
  int         mode_before; ///< The verify mode before the action; a new SSL object has VERIFY_NONE.
  int         mode_after;  ///< The verify mode after the action.
};
} // end anonymous namespace

// Each row runs on a look-alike that, like QUICNetVConnection, is not an SSLNetVConnection, and on an
// SSLNetVConnection; both must give the same result.
TEMPLATE_TEST_CASE("VerifyClient applies the level and keeps the CA override", "[sni][verify_client]", NonSSLNetVConnection,
                   PeerSSLNetVConnection)
{
  // No row names raw public keys, so only a row with a CA override has a trust to attach.
  auto const test = GENERATE(values<VerifyClientCase>({
    {"STRICT",                                                  LEVEL_STRICT,   no_ca,   no_ca,  VERIFY_NONE,   VERIFY_STRICT  },
    {"MODERATE",                                                LEVEL_MODERATE, no_ca,   no_ca,  VERIFY_NONE,   VERIFY_MODERATE},
    {"NONE over a default that asks for a certificate",         LEVEL_NONE,     no_ca,   no_ca,  ASKS_FOR_CERT, VERIFY_NONE    },
    {"NONE over a default that needs a certificate",            LEVEL_NONE,     no_ca,   no_ca,  NEEDS_CERT,    VERIFY_NONE    },
    {"STRICT with a CA file",                                   LEVEL_STRICT,   ca_file, no_ca,  VERIFY_NONE,   VERIFY_STRICT  },
    {"MODERATE with a CA directory",                            LEVEL_MODERATE, no_ca,   ca_dir, VERIFY_NONE,   VERIFY_MODERATE},
    {"STRICT with a CA file and a CA directory",                LEVEL_STRICT,   ca_file, ca_dir, VERIFY_NONE,   VERIFY_STRICT  },
    {"NONE with a CA file, the default asks for a certificate", LEVEL_NONE,     ca_file, no_ca,  ASKS_FOR_CERT, VERIFY_NONE    },
  }));
  CAPTURE(test.description, test.level, test.ca_file, test.ca_dir, test.mode_before);

  auto         vc = std::make_unique<TestType>();
  SSLObject    ssl;
  VerifyClient action{test.level, test.ca_file, test.ca_dir};

  vc->bind_to(ssl.get());
  SSL_set_verify(ssl.get(), test.mode_before, nullptr);
  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(SSL_get_verify_mode(ssl.get()) == test.mode_after);

  // TLSSNISupport keeps only the CA file and directory the entry names: applySNISettingsAfterCertHooks() applies
  // them again after the SSL_CTX switch, and the BoringSSL custom verify callback reads whether each is set.
  auto const &hints = vc->hints_from_sni;

  CHECK(hints.verify_client_ca_file.has_value() == !test.ca_file.empty());
  CHECK(hints.verify_client_ca_file.value_or("") == test.ca_file);
  CHECK(hints.verify_client_ca_dir.has_value() == !test.ca_dir.empty());
  CHECK(hints.verify_client_ca_dir.value_or("") == test.ca_dir);

  // setClientCertCACerts() records in TLSBasicSupport which CA override it loaded, or that the load failed. Of these
  // connections, only the SSLNetVConnection binds TLSBasicSupport. A CA directory that does not exist still loads,
  // so for a directory this checks only that the action passed it on.
  if constexpr (std::is_base_of_v<TLSBasicSupport, TestType>) {
    TLSBasicSupport *tbs    = TLSBasicSupport::getInstance(ssl.get());
    bool             failed = false;
    auto const       scope  = digestClientCAScope(test.ca_file, test.ca_dir, failed);

    REQUIRE(tbs != nullptr);
    REQUIRE_FALSE(failed);
    CHECK_FALSE(tbs->verify_scope_digest_failed());
    CHECK(tbs->get_verify_scope_digest() == scope);
  }
}

TEMPLATE_TEST_CASE("VerifyClient keeps the stored CA override when a later action has none", "[sni][verify_client]",
                   NonSSLNetVConnection, PeerSSLNetVConnection)
{
  auto      vc = std::make_unique<TestType>();
  SSLObject ssl;

  vc->bind_to(ssl.get());

  // The first action attaches a trust for its CA override; the second has none to attach, so it must leave the first.
  VerifyClient with_override{LEVEL_STRICT, ca_file, no_ca};
  VerifyClient without_override{LEVEL_MODERATE, no_ca, no_ca};

  CHECK(with_override.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(without_override.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  REQUIRE(vc->hints_from_sni.verify_client_ca_file.has_value());
  CHECK(*vc->hints_from_sni.verify_client_ca_file == ca_file);
}

// TLSBasicSupport records the CA scope that this checks, and NonSSLNetVConnection binds none, so this runs on an
// SSLNetVConnection only.
TEST_CASE("VerifyClient applies the stored CA override to the SSL object again when a later action has none",
          "[sni][verify_client]")
{
  auto      vc = std::make_unique<PeerSSLNetVConnection>();
  SSLObject ssl;

  vc->bind_to(ssl.get());

  bool       failed = false;
  auto const scope  = digestClientCAScope(ca_file, ca_dir, failed);

  REQUIRE_FALSE(failed);
  REQUIRE(scope.has_value());

  VerifyClient     with_override{LEVEL_STRICT, ca_file, ca_dir};
  VerifyClient     without_override{LEVEL_MODERATE, no_ca, no_ca};
  TLSBasicSupport *tbs = TLSBasicSupport::getInstance(ssl.get());

  REQUIRE(tbs != nullptr);
  CHECK(with_override.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(without_override.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(tbs->get_verify_scope_digest() == scope);
  CHECK(sk_X509_NAME_num(SSL_get_client_CA_list(ssl.get())) > 0);
}

TEMPLATE_TEST_CASE("VerifyClient attaches raw public keys as the trust where the build supports them", "[sni][verify_client]",
                   NonSSLNetVConnection, PeerSSLNetVConnection)
{
#if TS_USE_RPK
  constexpr int  ACTION_RESULT       = SSL_TLSEXT_ERR_OK;
  constexpr long KEY_REFERENCES_LEFT = 2; ///< The test's, and the one in the trust that the SSL object keeps.
#else
  // A build without raw public key support has nothing to attach the keys to, so the entry fails closed.
  constexpr int  ACTION_RESULT       = SSL_TLSEXT_ERR_ALERT_FATAL;
  constexpr long KEY_REFERENCES_LEFT = 1; ///< Only the test's: the trust went away with the action.
#endif

  auto       vc = std::make_unique<TestType>();
  SSLObject  ssl;
  auto const keys = std::make_shared<const SSLRPKUtils::TrustedKeySet>();

  vc->bind_to(ssl.get());

  {
    VerifyClient action{LEVEL_STRICT, no_ca, no_ca, keys, "keys"};

    CHECK(action.SNIAction(*ssl, no_context) == ACTION_RESULT);
  }

  // With the action gone, only the SSL object can keep the trust, and with it the keys, alive.
  CHECK(keys.use_count() == KEY_REFERENCES_LEFT);
}

TEST_CASE("VerifyClient does nothing when nothing is bound to the SSL object", "[sni][verify_client]")
{
  auto const test = GENERATE(values<VerifyClientCase>({
    {"STRICT",                                          LEVEL_STRICT, no_ca,   no_ca, VERIFY_NONE,   VERIFY_NONE  },
    {"STRICT with a CA file",                           LEVEL_STRICT, ca_file, no_ca, VERIFY_NONE,   VERIFY_NONE  },
    {"NONE over a default that asks for a certificate", LEVEL_NONE,   no_ca,   no_ca, ASKS_FOR_CERT, ASKS_FOR_CERT},
  }));
  CAPTURE(test.description, test.level, test.ca_file, test.ca_dir, test.mode_before);

  SSLObject    ssl;
  VerifyClient action{test.level, test.ca_file, test.ca_dir};

  SSL_set_verify(ssl.get(), test.mode_before, nullptr);
  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(SSL_get_verify_mode(ssl.get()) == test.mode_after);
}

TEST_CASE("TunnelDestination needs TLS tunnel support", "[sni][tunnel_route]")
{
  SECTION("a connection without TLS tunnel support is refused")
  {
    auto              vc = std::make_unique<NonSSLNetVConnection>();
    SSLObject         ssl;
    TunnelDestination action{"tunnel.example.com:443", SNIRoutingType::BLIND, YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};

    vc->bind_to(ssl.get());
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
  }

  SECTION("a connection with TLS tunnel support is routed")
  {
    auto              vc = std::make_unique<NonSSLTunnelNetVConnection>();
    SSLObject         ssl;
    TunnelDestination action{"tunnel.example.com:443", SNIRoutingType::BLIND, YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};

    vc->bind_to(ssl.get());
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
    CHECK(vc->attributes == HttpProxyPort::TRANSPORT_BLIND_TUNNEL);
    CHECK(vc->has_tunnel_destination());
    CHECK(vc->get_tunnel_host() == "tunnel.example.com");
  }

  SECTION("the inbound local port is read from the connection")
  {
    auto              vc = std::make_unique<NonSSLTunnelNetVConnection>();
    SSLObject         ssl;
    TunnelDestination action{"tunnel.example.com:{inbound_local_port}", SNIRoutingType::FORWARD,
                             YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};

    vc->bind_to(ssl.get());
    vc->set_local("192.0.2.100", 8443);
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
    CHECK(vc->get_tunnel_host() == "tunnel.example.com");
    CHECK(vc->get_tunnel_port() == 8443);
  }

  SECTION("the PROXY protocol destination port is read from the connection")
  {
    auto              vc = std::make_unique<NonSSLTunnelNetVConnection>();
    SSLObject         ssl;
    TunnelDestination action{"tunnel.example.com:{proxy_protocol_port}", SNIRoutingType::FORWARD,
                             YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};
    IpEndpoint        dst = make_endpoint("192.0.2.100");

    ats_ip_port_cast(&dst.sa) = htons(9443);
    vc->bind_to(ssl.get());
    vc->set_proxy_protocol_info(ProxyProtocol{ProxyProtocolVersion::V1, AF_INET, make_endpoint("10.1.2.3"), dst});
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
    CHECK(vc->get_tunnel_host() == "tunnel.example.com");
    CHECK(vc->get_tunnel_port() == 9443);
  }

  SECTION("nothing is bound to the SSL object")
  {
    SSLObject         ssl;
    TunnelDestination action{"tunnel.example.com:443", SNIRoutingType::BLIND, YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};

    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  }
}

TEST_CASE("TunnelDestination routes an SSLNetVConnection", "[sni][tunnel_route]")
{
  auto              vc = std::make_unique<PeerSSLNetVConnection>();
  SSLObject         ssl;
  TunnelDestination action{"tunnel.example.com:443", SNIRoutingType::BLIND, YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};

  vc->bind_to(ssl.get());

  CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  CHECK(vc->attributes == HttpProxyPort::TRANSPORT_BLIND_TUNNEL);
  CHECK(vc->has_tunnel_destination());
  CHECK(vc->get_tunnel_host() == "tunnel.example.com");
}

#if TS_USE_QUIC == 1 && TS_HAS_OPENSSL_QUIC
// A real QUICNetVConnection on a TLS object, without a QUIC handshake: this checks the attach and what the actions
// then do with the connection.
TEST_CASE("An OpenSSL QUIC QUICNetVConnection attaches itself to its SSL object", "[sni][quic]")
{
  [[maybe_unused]] static bool const quic_initialized = (QUIC::init(), QUICConfig::startup(), true);

  ScopedAclSubjects subjects{IpAllow::Subject::PEER};
  std::string       allow_list{"10.1.0.0/16"};
  SNI_IpAllow       action{allow_list, server_name};
  auto              vc = std::make_unique<QUICNetVConnection>();
  SSLObject         ssl;

  vc->init(ssl.get(), nullptr);
  // init() also makes QUIC-only calls, which fail on this TLS object; don't leave their errors queued.
  ERR_clear_error();
  REQUIRE(NetVCAccess(ssl.get()) == vc.get());

  SECTION("SNI_IpAllow accepts a peer in the list")
  {
    vc->set_quic_endpoints(make_endpoint("192.0.2.100"), make_endpoint("10.1.2.3"));
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  }

  SECTION("SNI_IpAllow refuses a peer outside the list")
  {
    vc->set_quic_endpoints(make_endpoint("192.0.2.100"), make_endpoint("10.2.0.1"));
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
  }

  SECTION("VerifyClient applies STRICT")
  {
    VerifyClient verify{LEVEL_STRICT, no_ca, no_ca};
    CHECK(verify.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
    CHECK(SSL_get_verify_mode(ssl.get()) == VERIFY_STRICT);
  }

  SECTION("VerifyClient keeps the CA override in TLSSNISupport")
  {
    VerifyClient verify{LEVEL_STRICT, ca_file, no_ca};
    CHECK(verify.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
    REQUIRE(vc->hints_from_sni.verify_client_ca_file.has_value());
    CHECK(*vc->hints_from_sni.verify_client_ca_file == ca_file);
  }

  SECTION("TunnelDestination refuses it")
  {
    TunnelDestination tunnel{"tunnel.example.com:443", SNIRoutingType::BLIND, YamlSNIConfig::TunnelPreWarm::UNSET, no_alpn};
    CHECK(tunnel.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
  }
}
#endif

#if TS_USE_QUIC == 1 && TS_HAS_QUICHE
// A quiche QUICNetVConnection that sets its peer address itself, as the packet handler would.
class PeerQUICNetVConnection : public QUICNetVConnection
{
public:
  void
  set_peer(const char *ip)
  {
    IpEndpoint ep = make_endpoint(ip);

    set_remote_addr(&ep.sa);
    got_remote_addr = true;
  }
};

// A real quiche QUICNetVConnection on a TLS object, without a QUIC handshake: init() only stores its arguments and binds
// the SSL object, so this checks the attach and what SNI_IpAllow then does with the connection.
TEST_CASE("A quiche QUICNetVConnection attaches itself to its SSL object", "[sni][quic]")
{
  [[maybe_unused]] static bool const quic_initialized = (QUIC::init(), true);

  ScopedAclSubjects      subjects{IpAllow::Subject::PEER};
  std::string            allow_list{"10.1.0.0/16"};
  SNI_IpAllow            action{allow_list, server_name};
  auto                   vc = std::make_unique<PeerQUICNetVConnection>();
  SSLObject              ssl;
  QUICConnectionId const cid = QUICConnectionId::random();

  vc->init(QUICVersion{1}, cid, cid, cid, cid, nullptr, nullptr, nullptr, nullptr, ssl.get());
  REQUIRE(NetVCAccess(ssl.get()) == vc.get());

  SECTION("SNI_IpAllow accepts a peer in the list")
  {
    vc->set_peer("10.1.2.3");
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_OK);
  }

  SECTION("SNI_IpAllow refuses a peer outside the list")
  {
    vc->set_peer("10.2.0.1");
    CHECK(action.SNIAction(*ssl, no_context) == SSL_TLSEXT_ERR_ALERT_FATAL);
  }
}
#endif
