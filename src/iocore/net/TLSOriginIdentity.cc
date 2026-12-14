/** @file

  TLS origin certificate identity and verification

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

#include "iocore/net/NetVConnection.h"
#include "iocore/net/SSLSNIConfig.h"
#include "iocore/net/TLSBasicSupport.h"
#include "iocore/net/TLSOriginIdentity.h"
#include "iocore/net/YamlSNIConfig.h"
#include "P_SSLClientUtils.h"
#include "P_SSLConfig.h"

#include <tscore/Diags.h>
#include <tscore/ink_assert.h>
#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>
#include <tscore/ScopedOpenSSL.h>
#include <tscore/X509HostnameValidator.h>
#include <tsutil/DbgCtl.h>

#include <swoc/swoc_meta.h>

#include <openssl/ssl.h>

#include <string>
#include <variant>

namespace
{
DbgCtl dbg_ctl_ssl_verify{"ssl_verify"};

// A name, or without one the address, that a request's own connection would verify; see TLSOriginIdentity.
using Identity = std::variant<std::string, swoc::IPEndpoint>;

bool is_ip_str(std::string_view sni);

// The policy the request's own connection would verify under: its override, else its next hop's, else the global one.
YamlSNIConfig::Policy resolve_request_policy(Identity const &identity, YamlSNIConfig::Policy txn_policy);

// Whether the connection's own handshake enforced verification if the request's own connection would. A handshake that
// only warned about a failed check may have accepted a peer that the request's policy would reject. Logs a refusal.
bool is_handshake_as_strict_as(NetVConnection *vc, YamlSNIConfig::Policy request_policy);

// Whether the certificate the connection's peer presented proves identity. Logs a match for debugging.
bool is_identity_proven(TLSBasicSupport const &tls, Identity const &identity);

// Whether a request whose identity the connection's certificate does not prove may still ride the connection, which is
// so only if the request's own connection would continue past the mismatch. Logs the outcome.
bool may_continue_past_mismatch(NetVConnection *vc, Identity const &identity, YamlSNIConfig::Policy request_policy);

// The identity as text, for log messages and as the key that selects its next hop's settings.
std::string get_identity_text(Identity const &identity);

// The certificate the peer presented on the connection, or nullptr if it presented none.
scoped_X509 get_peer_certificate(TLSBasicSupport const &tls);
bool        verify_identity(X509 *cert, swoc::IPEndpoint const &addr, char **matched_name);
bool        verify_identity(X509 *cert, std::string const &name, char **matched_name);

} // end anonymous namespace

TLSOriginIdentity
TLSOriginIdentity::of_connection(std::string_view sni, sockaddr const *addr)
{
  if (sni.empty() || is_ip_str(sni)) {
    return TLSOriginIdentity{addr};
  } else {
    return TLSOriginIdentity{sni};
  }
}

TLSOriginIdentity::TLSOriginIdentity(sockaddr const *addr) : _identity{swoc::IPEndpoint{addr}} {}

TLSOriginIdentity::TLSOriginIdentity(std::string_view name) : _identity{std::string(name)}
{
  ink_assert(!name.empty());
  ink_assert(!is_ip_str(name));
}

bool
tls_origin_may_carry(NetVConnection *vc, TLSOriginIdentity const &identity, YamlSNIConfig::Policy txn_policy)
{
  ink_release_assert(vc != nullptr && "attempt to verify TLS identity of null vconn");

  auto *tls{vc->get_service<TLSBasicSupport>()};
  ink_release_assert(tls != nullptr && "attempt to verify TLS identity of non-TLS vconn");
  ink_release_assert(tls->get_tls_handle() != nullptr && "attempt to verify TLS identity of vconn without a TLS session");

  auto const request_policy = resolve_request_policy(identity._identity, txn_policy);

  if (request_policy == YamlSNIConfig::Policy::DISABLED) {
    return true;
  }

  if (!is_handshake_as_strict_as(vc, request_policy)) {
    return false;
  }

  return is_identity_proven(*tls, identity._identity) || may_continue_past_mismatch(vc, identity._identity, request_policy);
}

namespace
{

bool
is_ip_str(std::string_view sni)
{
  IpEndpoint ip;
  return ats_ip_pton(sni, &ip) == 0;
}

YamlSNIConfig::Policy
resolve_request_policy(Identity const &identity, YamlSNIConfig::Policy txn_policy)
{
  SSLConfig::scoped_config params;
  SNIConfig::scoped_config sni_params;

  return resolve_verify_server_policy(txn_policy, sni_params->get_property_config(get_identity_text(identity)), params);
}

bool
is_handshake_as_strict_as(NetVConnection *vc, YamlSNIConfig::Policy request_policy)
{
  if (request_policy == YamlSNIConfig::Policy::ENFORCED && vc->options.verifyServerPolicy != YamlSNIConfig::Policy::ENFORCED) {
    Dbg(dbg_ctl_ssl_verify, "Origin connection was not verified under an enforced policy. Action=RejectReuse");
    return false;
  }
  return true;
}

bool
is_identity_proven(TLSBasicSupport const &tls, Identity const &identity)
{
  scoped_X509 const cert{get_peer_certificate(tls)};
  char             *matched_name = nullptr;
  bool const        verified =
    cert != nullptr && std::visit([&](auto const &id) { return verify_identity(cert.get(), id, &matched_name); }, identity);

  if (verified) {
    std::string const expected = get_identity_text(identity);
    Dbg(dbg_ctl_ssl_verify, "Hostname %.*s verified OK for session reuse, matched %s", static_cast<int>(expected.length()),
        expected.data(), matched_name != nullptr ? matched_name : "<unknown>");
  }
  ats_free(matched_name);
  return verified;
}

bool
may_continue_past_mismatch(NetVConnection *vc, Identity const &identity, YamlSNIConfig::Policy request_policy)
{
  std::string const expected = get_identity_text(identity);
  char              buff[INET6_ADDRSTRLEN];
  const char       *server_name = vc->options.ssl_servername ? vc->options.ssl_servername.get() : "<unknown>";
  ats_ip_ntop(vc->get_effective_remote_addr(), buff, INET6_ADDRSTRLEN);

  if (request_policy == YamlSNIConfig::Policy::PERMISSIVE) {
    SiteThrottledWarning("Origin hostname (%.*s) not in certificate for session reuse. Action=ContinueReuse server=%s(%s)",
                         static_cast<int>(expected.length()), expected.data(), server_name, buff);
    return true;
  }
  Dbg(dbg_ctl_ssl_verify, "Origin hostname (%.*s) not in certificate for session reuse. Action=RejectReuse server=%s(%s)",
      static_cast<int>(expected.length()), expected.data(), server_name, buff);
  return false;
}

std::string
get_identity_text(Identity const &identity)
{
  return std::visit(swoc::meta::vary{[](std::string const &name) { return name; },
                                     [](swoc::IPEndpoint const &addr) {
                                       char text[INET6_ADDRSTRLEN];
                                       return std::string{ats_ip_ntop(&addr.sa, text, sizeof(text))};
                                     }},
                    identity);
}

scoped_X509
get_peer_certificate(TLSBasicSupport const &tls)
{
  SSL *ssl{tls.get_tls_handle()};
#ifdef OPENSSL_IS_AT_LEAST_OPENSSL3
  return scoped_X509{SSL_get1_peer_certificate(ssl)};
#else
  return scoped_X509{SSL_get_peer_certificate(ssl)};
#endif
}

bool
verify_identity(X509 *cert, swoc::IPEndpoint const &addr, char **matched_name)
{
  char text[INET6_ADDRSTRLEN];

  return is_cert_for_ip(cert, &addr.sa, ats_ip_ntop(&addr.sa, text, sizeof(text)), matched_name);
}

bool
verify_identity(X509 *cert, std::string const &name, char **matched_name)
{
  return validate_hostname(cert, name, false, matched_name);
}

} // end anonymous namespace
