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

#include <swoc/IPEndpoint.h>

extern "C" {
#include <sys/socket.h>
}

#include <string>
#include <string_view>
#include <variant>

class NetVConnection;

class TLSOriginIdentity
{
public:
  static TLSOriginIdentity of_connection(std::string_view sni, sockaddr const *addr);

private:
  using cert_name_t = std::string;
  std::variant<cert_name_t, swoc::IPEndpoint> _identity;

  explicit TLSOriginIdentity(sockaddr const *addr);
  explicit TLSOriginIdentity(std::string_view name);

  friend bool tls_origin_may_carry(NetVConnection *vc, TLSOriginIdentity const &identity);
};

bool tls_origin_may_carry(NetVConnection *vc, TLSOriginIdentity const &identity);
