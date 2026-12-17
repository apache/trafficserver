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
#pragma once

#include "iocore/net/YamlSNIConfig.h"

#include <swoc/IPEndpoint.h>

extern "C" {
#include <sys/socket.h>
}

#include <string>
#include <string_view>
#include <variant>

class NetVConnection;

/** The origin identity that a request's own TLS connection would verify.

    A pooled origin connection may carry a request only if its certificate
    proves the identity the request would have verified on a fresh
    connection. That identity is the request's SNI host name or, when the
    request sends no SNI or an IP-literal one, the origin's IP address.

    @par Lifetime
      An identity does not refer to the arguments it was made from, so it may
      outlive them.

    @see of_connection
    @see tls_origin_may_carry
 */
class TLSOriginIdentity
{
public:
  /** Make the identity a request's own connection to an origin would verify.

      @param[in] sni The SNI the request's own connection would send, or empty
        if it would send none. Text that parses as an IP address, including
        shorthand such as @c 127.1, counts as an IP literal.
      @param[in] addr The origin's address.

      @return The host name @a sni, or the IP address of @a addr if @a sni is
        empty or an IP literal.

      @pre @a addr points to an IPv4 or IPv6 socket address.

      @par Thread Safety
        Thread-safe.

      @see tls_origin_may_carry
   */
  static TLSOriginIdentity of_connection(std::string_view sni, sockaddr const *addr);

private:
  using cert_name_t = std::string;
  std::variant<cert_name_t, swoc::IPEndpoint> _identity;

  explicit TLSOriginIdentity(sockaddr const *addr);
  explicit TLSOriginIdentity(std::string_view name);

  friend bool tls_origin_may_carry(NetVConnection *vc, TLSOriginIdentity const &identity, YamlSNIConfig::Policy txn_policy);
};

/** Whether a pooled TLS origin connection may carry a new request without weakening the request's server verification.

    Reuse must not hand a request to a peer that the request's own connection would have rejected. The request's policy is
    @a txn_policy, else that of the sni.yaml next-hop entry for @a identity, else the global policy. Under that policy:
    - @c DISABLED or @c PERMISSIVE: @a vc may carry the request.
    - @c ENFORCED: @a vc may carry the request only if its own handshake ran under @c ENFORCED and the certificate its peer
      presented proves @a identity.

    A certificate proves a name if a DNS SAN or the subject common name matches it, wildcards included. It proves an address
    if an IP SAN holds that address, or if a DNS SAN or the common name matches the address's text.

    @param[in] vc The pooled origin connection.
    @param[in] identity The identity the request's own connection would verify.
    @param[in] txn_policy The request's own verification policy override, or @c YamlSNIConfig::Policy::UNSET if it has none.

    @return @c true if @a vc may carry the request.

    @pre @a vc is a TLS connection whose handshake has completed.

    @post If the request's policy is @c PERMISSIVE and the certificate does not prove @a identity, a warning is logged.

    @note @a vc is judged by the policy its handshake ran under, so after a reload makes the request's policy @c ENFORCED,
      connections whose handshakes ran under a weaker policy may not carry it.

    @note A peer that presented no certificate, such as one that negotiated a raw public key, never proves an identity.
      Callers must judge such connections by other means.

    @par Thread Safety
      Safe to call concurrently for distinct @a vc. Concurrent callers for the same @a vc must hold its mutex.

    @see TLSOriginIdentity::of_connection
 */
bool tls_origin_may_carry(NetVConnection *vc, TLSOriginIdentity const &identity, YamlSNIConfig::Policy txn_policy);
