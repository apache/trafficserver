/** @file

  SNI based Configuration in ATS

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

#include "iocore/net/SNIActionItem.h"
#include "iocore/net/SSLTypes.h"
#include "iocore/net/YamlSNIConfig.h"
#include "tscore/ink_inet.h"
#include "tscore/Ptr.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include "swoc/Errata.h"
#include "swoc/TextView.h"
#include "swoc/swoc_file.h"
#include <vector>

struct ClientTrust;

class NetVConnection;

class ControlQUIC : public ActionItem
{
public:
#if TS_USE_QUIC == 1
  ControlQUIC(bool turn_on) : enable_quic(turn_on) {}
#else
  ControlQUIC(bool /* turn_on ATS_UNUSED */) {}
#endif
  ~ControlQUIC() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
#if TS_USE_QUIC == 1
  bool enable_quic = false;
#endif
};

class ControlH2 : public ActionItem
{
public:
  ControlH2(bool turn_on) : enable_h2(turn_on) {}
  ~ControlH2() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  bool enable_h2 = false;
};

class HTTP2BufferWaterMark : public ActionItem
{
public:
  HTTP2BufferWaterMark(int value) : value(value) {}
  ~HTTP2BufferWaterMark() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2InitialWindowSizeIn : public ActionItem
{
public:
  HTTP2InitialWindowSizeIn(int value) : value(value) {}
  ~HTTP2InitialWindowSizeIn() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2MaxSettingsFramesPerMinute : public ActionItem
{
public:
  HTTP2MaxSettingsFramesPerMinute(int value) : value(value) {}
  ~HTTP2MaxSettingsFramesPerMinute() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2MaxPingFramesPerMinute : public ActionItem
{
public:
  HTTP2MaxPingFramesPerMinute(int value) : value(value) {}
  ~HTTP2MaxPingFramesPerMinute() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2MaxPriorityFramesPerMinute : public ActionItem
{
public:
  HTTP2MaxPriorityFramesPerMinute(int value) : value(value) {}
  ~HTTP2MaxPriorityFramesPerMinute() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2MaxRstStreamFramesPerMinute : public ActionItem
{
public:
  HTTP2MaxRstStreamFramesPerMinute(int value) : value(value) {}
  ~HTTP2MaxRstStreamFramesPerMinute() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class HTTP2MaxContinuationFramesPerMinute : public ActionItem
{
public:
  HTTP2MaxContinuationFramesPerMinute(int value) : value(value) {}
  ~HTTP2MaxContinuationFramesPerMinute() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int value = -1;
};

class TunnelDestination : public ActionItem
{
  // ID of the configured variable. This will be used to know which function
  // should be called when processing the tunnel destination.
  enum OpId : int32_t {
    MATCH_GROUPS,                 // Deal with configured groups.
    MAP_WITH_RECV_PORT,           // Use port from inbound local
    MAP_WITH_PROXY_PROTOCOL_PORT, // Use port from the proxy protocol
    MAX                           // Always at the end and do not change the value of the above items.
  };

public:
  // The sni.yaml loader checks a destination port against these too.
  static constexpr std::string_view MAP_WITH_RECV_PORT_STR           = "{inbound_local_port}";
  static constexpr std::string_view MAP_WITH_PROXY_PROTOCOL_PORT_STR = "{proxy_protocol_port}";

  TunnelDestination(const std::string_view &dest, SNIRoutingType type, YamlSNIConfig::TunnelPreWarm prewarm,
                    const std::vector<int> &alpn);
  ~TunnelDestination() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

  /**
   * `tunnel_route` may contain matching groups ie: `$1` which needs to be replaced by the corresponding
   * captured group from the `fqdn`, this function will replace them using proper group string. Matching
   * groups could be at any order.
   */
  static std::string replace_match_groups(std::string_view dst, const ActionItem::Context::CapturedGroupViewVec &groups,
                                          bool &port_is_dynamic);

private:
  static bool is_number(std::string_view s);

  std::string destination;

  /// The start position of a tunnel destination variable, such as '{proxy_protocol_port}'.
  size_t                       var_start_pos{0};
  SNIRoutingType               type           = SNIRoutingType::NONE;
  YamlSNIConfig::TunnelPreWarm tunnel_prewarm = YamlSNIConfig::TunnelPreWarm::UNSET;
  const std::vector<int>      &alpn_ids;

  /** The indexes of the mapping functions that need to be called. On
  creation, we decide which functions need to be called, add the coressponding
  indexes and then we call those functions with the relevant data.
  */
  std::vector<OpId> fnArrIndexes;

  /// tunnel_route destination callback array.
  static std::array<std::function<std::string(std::string_view, // destination view
                                              size_t,           // The start position for any relevant tunnel_route variable.
                                              const Context &,  // Context
                                              NetVConnection *, // Net vc to get the port.
                                              bool &            // Whether the port is derived from information on the wire.
                                              )>,
                    OpId::MAX>
    fix_destination;
};

class VerifyClient : public ActionItem
{
  uint8_t     mode;
  std::string ca_file;
  std::string ca_dir;
  /// The trust a connection this entry covers gets in place of the global settings, or null if the
  /// entry names no trusted credentials of its own.
  Ptr<ClientTrust> trust;

public:
  /** @param param The verify_client level, the same values as proxy.config.ssl.client.certification_level.
      @param file The entry's CA file from verify_client_ca_certs, or empty if it names none.
      @param dir The entry's CA directory from verify_client_ca_certs, or empty if it names none.
      @param keys The client raw public keys the entry trusts, or nullptr if it names none.
      @param digest Identifies @a keys in the session id context.
   */
  VerifyClient(uint8_t param, std::string_view file, std::string_view dir,
               std::shared_ptr<const SSLRPKUtils::TrustedKeySet> keys = nullptr, std::string_view digest = {});
  VerifyClient(const char *param, std::string_view file, std::string_view dir) : VerifyClient(atoi(param), file, dir) {}
  ~VerifyClient() override;

  int SNIAction(SSL &ssl, const Context &ctx) const override;

  bool TestClientSNIAction(const char *servername, const IpEndpoint &ep, int &policy) const override;

  // No copying or moving.
  VerifyClient(VerifyClient const &)            = delete;
  VerifyClient &operator=(VerifyClient const &) = delete;
};

class HostSniPolicy : public ActionItem
{
  uint8_t policy;

public:
  HostSniPolicy(const char *param) : policy(atoi(param)) {}
  HostSniPolicy(uint8_t param) : policy(param) {}
  ~HostSniPolicy() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

  bool TestClientSNIAction(const char *servername, const IpEndpoint &ep, int &in_policy) const override;
};

class TLSValidProtocols : public ActionItem
{
  bool          unset = true;
  unsigned long protocol_mask;
  int           min_ver = -1;
  int           max_ver = -1;

public:
#ifdef SSL_OP_NO_TLSv1_3
  static const unsigned long max_mask = SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 | SSL_OP_NO_TLSv1_2 | SSL_OP_NO_TLSv1_3;
#else
  static const unsigned long max_mask = SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 | SSL_OP_NO_TLSv1_2;
#endif
  TLSValidProtocols() : protocol_mask(max_mask) {}
  TLSValidProtocols(unsigned long protocols);
  TLSValidProtocols(int min_ver, int max_ver) : unset(false), protocol_mask(0), min_ver(min_ver), max_ver(max_ver) {}

  int SNIAction(SSL &ssl, const Context & /* ctx */) const override;
};

class SNI_IpAllow : public ActionItem
{
  swoc::IPRangeSet ip_addrs;
  std::string      server_name;
  bool             is_filtering{false}; ///< Whether ip_allow is set, so that only the clients in @c ip_addrs are let in.

public:
  SNI_IpAllow(std::string_view ip_allow, std::string_view servername);

  int SNIAction(SSL &ssl, const Context &ctx) const override;

  bool TestClientSNIAction(const char *servrername, const IpEndpoint &ep, int &policy) const override;

  /** Load the addresses of an @c ip_allow value.
   *
   * @param ip_allow A list of IP addresses in text form, separated by commas or newlines, or the path of a file with such a
   * list after a '@'. A path that is not absolute is relative to the configuration directory.
   * @param ip_addrs The loaded addresses are added here.
   * @return Why the value cannot be used: the file cannot be read, an entry is not an address, network, or range, or a value
   * that is not empty has no entries.
   */
  static swoc::Errata load(std::string_view ip_allow, swoc::IPRangeSet &ip_addrs);

  /** Find the file that an @c ip_allow value names.
   *
   * @return The path of the file, or an empty path if @a ip_allow is itself the list.
   */
  static swoc::file::path list_file(std::string_view ip_allow);
};

/**
   Override proxy.config.ssl.client.sni_policy by client_sni_policy in sni.yaml
 */
class OutboundSNIPolicy : public ActionItem
{
public:
  OutboundSNIPolicy(const std::string_view &p) : policy(p) {}
  ~OutboundSNIPolicy() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  std::string_view policy{};
};

class ServerMaxEarlyData : public ActionItem
{
public:
  ServerMaxEarlyData(uint32_t value)
#if TS_HAS_TLS_EARLY_DATA
    : server_max_early_data(value)
#endif
  {
  }
  ~ServerMaxEarlyData() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

#if TS_HAS_TLS_EARLY_DATA
private:
  uint32_t server_max_early_data = 0;
#endif
};

/**
   Override session ticket support by ssl_ticket_enabled in sni.yaml
 */
class ServerSessionTicketEnabled : public ActionItem
{
public:
  ServerSessionTicketEnabled(int value) : session_ticket_enabled(value) {}
  ~ServerSessionTicketEnabled() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int session_ticket_enabled = 0;
};

/**
   Override the number of issued TLSv1.3 session tickets by ssl_ticket_number in sni.yaml
 */
class ServerSessionTicketNumber : public ActionItem
{
public:
  ServerSessionTicketNumber(int value) : session_ticket_number(value) {}
  ~ServerSessionTicketNumber() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  int session_ticket_number = 0;
};

/**
   Override proxy.config.ssl.server.cipher_suite by server_cipher_suite in sni.yaml
 */
class ServerCipherSuite : public ActionItem
{
public:
  ServerCipherSuite(std::string const &p) : server_cipher_suite(p) {}
  ~ServerCipherSuite() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  std::string const server_cipher_suite{};
};

/**
   Override proxy.config.ssl.server.TLSv1_3.cipher_suites by server_TLSv1_3_cipher_suites in sni.yaml
 */
class ServerTLSv1_3CipherSuites : public ActionItem
{
public:
  ServerTLSv1_3CipherSuites(std::string const &p) : server_TLSV1_3_cipher_suites(p) {}
  ~ServerTLSv1_3CipherSuites() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  std::string const server_TLSV1_3_cipher_suites{};
};

/**
   Override proxy.config.ssl.server.groups_list by server_groups_list in sni.yaml
 */
class ServerGroupsList : public ActionItem
{
public:
  ServerGroupsList(std::string const &p) : server_groups_list(p) {}
  ~ServerGroupsList() override {}

  int SNIAction(SSL &ssl, const Context &ctx) const override;

private:
  std::string const server_groups_list{};
};
