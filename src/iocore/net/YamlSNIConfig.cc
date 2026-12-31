/** @file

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

#include "iocore/net/YamlSNIConfig.h"

#include <utility>
#include <set>
#include <string_view>
#include <string>
#include <limits>
#include <exception>
#include <cstdint>
#include <algorithm>
#include <cctype>

#include <yaml-cpp/yaml.h>
#include <openssl/ssl.h>
#include <netinet/in.h>

#include "swoc/TextView.h"
#include "swoc/bwf_base.h"

#include "iocore/net/YamlSNIConfig.h"
#include "SNIActionPerformer.h"
#include "P_SSLConfig.h"
#include "P_SSLUtils.h"
#include "iocore/net/NetVConnection.h"
#include "iocore/net/TLSTunnelSupport.h"

#include "tsutil/ts_ip.h"
#include "tsutil/YamlCfg.h"

#include "tscore/Diags.h"
#include "tscore/EnumDescriptor.h"
#include "tscore/ink_assert.h"

#include "records/RecCore.h"
#include "records/RecHttp.h"

namespace
{
// Assuming node is value of [TS_tunnel_alpn]
void
load_tunnel_alpn(std::vector<int> &dst, const YAML::Node &node)
{
  if (!node.IsSequence()) {
    throw YAML::ParserException(node.Mark(), "\"tunnel_alpn\" is not sequence");
  }

  for (const auto &alpn : node) {
    auto value = alpn.as<std::string>();
    int  index = globalSessionProtocolNameRegistry.indexFor(value);
    if (index == SessionProtocolNameRegistry::INVALID) {
      throw YAML::ParserException(alpn.Mark(), "unknown value \"" + value + "\"");
    } else {
      dst.push_back(index);
    }
  }
}

// The number of match groups a connection to this fqdn captures: one for each
// '*' when the fqdn is a wildcard that SNIConfigParams files as a glob, and
// none for a name it matches exactly.
size_t
match_group_count(const std::string &fqdn)
{
  const ats_wildcard_matcher wildcard;
  return wildcard.match(fqdn.c_str()) ? std::count(fqdn.begin(), fqdn.end(), '*') : 0;
}

bool
is_port_template(std::string_view text)
{
  return text == TunnelDestination::MAP_WITH_RECV_PORT_STR || text == TunnelDestination::MAP_WITH_PROXY_PROTOCOL_PORT_STR;
}

// A port is a number from 1 to 65535 with no leading zero, one of the port
// templates, or a match group such as $1, optionally after such a number that
// the group continues. A match group is filled in from the server name for
// each connection, so its value is checked then, but it must name a group the
// fqdn captures. In the port the group number runs to the end of the
// destination, which is how TunnelDestination::replace_match_groups reads it,
// and it is one digit because groups above 9 are not supported.
bool
is_valid_tunnel_port(std::string_view port, size_t groups)
{
  if (is_port_template(port)) {
    return true;
  }
  if (auto dollar = port.find('$'); dollar != std::string_view::npos) {
    auto digits = port.substr(0, dollar);
    auto group  = port.substr(dollar + 1);
    return (digits.empty() || TLSTunnelSupport::parse_port(digits)) && group.size() == 1 && group.front() >= '1' &&
           static_cast<size_t>(group.front() - '0') <= groups;
  }
  return TLSTunnelSupport::parse_port(port).has_value();
}

// Why the match groups in a destination cannot be filled in as written, or an
// empty string if they can. TunnelDestination::replace_match_groups reads the
// number after each '$' up to the next '.' anywhere after it, or up to the next
// ':' when no '.' follows, or to the end. Under a wildcard fqdn it leaves a '$'
// it cannot fill in as written, which is not valid in a host name, and under an
// exact fqdn, which captures no groups, the destination is filled in as empty.
// So every '$' must start a group number of one digit naming a group the fqdn
// captures. Groups above 9 are not supported.
std::string
match_group_error(std::string_view destination, size_t groups)
{
  for (auto pos = destination.find('$'); pos != std::string_view::npos; pos = destination.find('$', pos + 1)) {
    auto const dot    = destination.find('.', pos);
    auto const end    = dot != std::string_view::npos ? dot : destination.find(':', pos);
    auto const number = destination.substr(pos + 1, end == std::string_view::npos ? end : end - pos - 1);
    if (number.empty() || !std::isdigit(static_cast<unsigned char>(number.front()))) {
      return "'$' is not followed by a match group number such as $1";
    }
    if (number.size() != 1) {
      return "match group \"$" + std::string(number) +
             "\" is not one digit followed by '.', ':' or the end of the destination; groups above 9 are not supported";
    }
    if (number.front() == '0' || static_cast<size_t>(number.front() - '0') > groups) {
      return "match group \"$" + std::string(number) + "\" names no group: the fqdn captures " + std::to_string(groups) +
             (groups == 1 ? " match group" : " match groups");
    }
  }
  return {};
}

size_t
port_template_count(std::string_view destination)
{
  size_t count = 0;
  for (auto name : {TunnelDestination::MAP_WITH_RECV_PORT_STR, TunnelDestination::MAP_WITH_PROXY_PROTOCOL_PORT_STR}) {
    for (auto pos = destination.find(name); pos != std::string_view::npos; pos = destination.find(name, pos + name.size())) {
      ++count;
    }
  }
  return count;
}

void
check_tunnel_port(const YAML::Node &route, const std::string &fqdn, const std::string &destination)
{
  auto const authority = TLSTunnelSupport::split_destination(destination);

  if (authority && authority->host.empty()) {
    throw YAML::ParserException(route.Mark(), "fqdn \"" + fqdn + "\": no host in tunnel destination \"" + destination + "\"");
  }
  // TunnelDestination fills a port template in by putting the port in place of the template and
  // everything after it, so a template reads as written only when it is the whole port.
  bool const is_template_port = authority && authority->port && is_port_template(*authority->port);
  if (!authority || (authority->port && !is_valid_tunnel_port(*authority->port, match_group_count(fqdn))) ||
      port_template_count(destination) != (is_template_port ? 1 : 0)) {
    throw YAML::ParserException(route.Mark(), "fqdn \"" + fqdn + "\": bad port in tunnel destination \"" + destination +
                                                "\": expected a number from 1 to 65535 with no leading zero, a match group such "
                                                "as $1 that the fqdn captures, " +
                                                std::string(TunnelDestination::MAP_WITH_RECV_PORT_STR) + " or " +
                                                std::string(TunnelDestination::MAP_WITH_PROXY_PROTOCOL_PORT_STR));
  }
  if (auto const error = match_group_error(destination, match_group_count(fqdn)); !error.empty()) {
    throw YAML::ParserException(route.Mark(),
                                "fqdn \"" + fqdn + "\": bad match group in tunnel destination \"" + destination + "\": " + error);
  }
}

} // namespace

swoc::Errata
YamlSNIConfig::loader(const std::string &cfgFilename)
{
  try {
    YAML::Node config = YAML::LoadFile(cfgFilename);
    if (config.IsNull()) {
      return {};
    }

    if (!config["sni"]) {
      return swoc::Errata("expected a toplevel 'sni' node");
    }

    config = config["sni"];
    if (!config.IsSequence()) {
      return swoc::Errata("expected sequence");
    }

    for (auto it = config.begin(); it != config.end(); ++it) {
      items.push_back(it->as<YamlSNIConfig::Item>());
    }
  } catch (std::exception &ex) {
    return swoc::Errata("exception - {}", ex.what());
  }

  return swoc::Errata();
}

void
YamlSNIConfig::Item::EnableProtocol(YamlSNIConfig::TLSProtocol proto)
{
  if (proto <= YamlSNIConfig::TLSProtocol::TLS_MAX) {
    if (protocol_unset) {
      protocol_mask  = TLSValidProtocols::max_mask;
      protocol_unset = false;
    }
    switch (proto) {
    case YamlSNIConfig::TLSProtocol::TLSv1:
      protocol_mask &= ~SSL_OP_NO_TLSv1;
      break;
    case YamlSNIConfig::TLSProtocol::TLSv1_1:
      protocol_mask &= ~SSL_OP_NO_TLSv1_1;
      break;
    case YamlSNIConfig::TLSProtocol::TLSv1_2:
      protocol_mask &= ~SSL_OP_NO_TLSv1_2;
      break;
    case YamlSNIConfig::TLSProtocol::TLSv1_3:
#ifdef SSL_OP_NO_TLSv1_3
      protocol_mask &= ~SSL_OP_NO_TLSv1_3;
#endif
      break;
    }
  }
}

void
YamlSNIConfig::Item::populate_sni_actions(action_vector_t &actions)
{
  if (offer_h2.has_value()) {
    actions.push_back(std::make_unique<ControlH2>(offer_h2.value()));
  }
  if (offer_quic.has_value()) {
    actions.push_back(std::make_unique<ControlQUIC>(offer_quic.value()));
  }
  if (verify_client_level != 255) {
    actions.push_back(std::make_unique<VerifyClient>(verify_client_level, verify_client_ca_file, verify_client_ca_dir,
                                                     verify_client_rpk_keys, verify_client_rpk_digest));
  }
  if (host_sni_policy != 255) {
    actions.push_back(std::make_unique<HostSniPolicy>(host_sni_policy));
  }
  if (valid_tls_version_min_in >= 0 || valid_tls_version_max_in >= 0) {
    actions.push_back(std::make_unique<TLSValidProtocols>(valid_tls_version_min_in, valid_tls_version_max_in));
  } else if (!protocol_unset) {
    actions.push_back(std::make_unique<TLSValidProtocols>(protocol_mask));
  }
  if (tunnel_destination.length() > 0) {
    actions.push_back(std::make_unique<TunnelDestination>(tunnel_destination, tunnel_type, tunnel_prewarm, tunnel_alpn));
  }
  if (!client_sni_policy.empty()) {
    actions.push_back(std::make_unique<OutboundSNIPolicy>(client_sni_policy));
  }
  if (!server_cipher_suite.empty()) {
    actions.push_back(std::make_unique<ServerCipherSuite>(server_cipher_suite));
  }
  if (!server_TLSv1_3_cipher_suites.empty()) {
    actions.push_back(std::make_unique<ServerTLSv1_3CipherSuites>(server_TLSv1_3_cipher_suites));
  }
  if (!server_groups_list.empty()) {
    actions.push_back(std::make_unique<ServerGroupsList>(server_groups_list));
  }
  if (ssl_ticket_enabled.has_value()) {
    actions.push_back(std::make_unique<ServerSessionTicketEnabled>(ssl_ticket_enabled.value()));
  }
  if (ssl_ticket_number.has_value()) {
#if defined(OPENSSL_IS_BORINGSSL)
    const char *servername = fqdn.empty() ? "*" : fqdn.c_str();
    Warning(
      "sni.yaml: BoringSSL does not support setting the session ticket number, so ssl_ticket_number does not apply for fqdn '%s'",
      servername);
#endif
    actions.push_back(std::make_unique<ServerSessionTicketNumber>(ssl_ticket_number.value()));
  }
  if (http2_buffer_water_mark.has_value()) {
    actions.push_back(std::make_unique<HTTP2BufferWaterMark>(http2_buffer_water_mark.value()));
  }
  if (http2_initial_window_size_in.has_value()) {
    actions.push_back(std::make_unique<HTTP2InitialWindowSizeIn>(http2_initial_window_size_in.value()));
  }
  if (http2_max_settings_frames_per_minute.has_value()) {
    actions.push_back(std::make_unique<HTTP2MaxSettingsFramesPerMinute>(http2_max_settings_frames_per_minute.value()));
  }
  if (http2_max_ping_frames_per_minute.has_value()) {
    actions.push_back(std::make_unique<HTTP2MaxPingFramesPerMinute>(http2_max_ping_frames_per_minute.value()));
  }
  if (http2_max_priority_frames_per_minute.has_value()) {
    actions.push_back(std::make_unique<HTTP2MaxPriorityFramesPerMinute>(http2_max_priority_frames_per_minute.value()));
  }
  if (http2_max_rst_stream_frames_per_minute.has_value()) {
    actions.push_back(std::make_unique<HTTP2MaxRstStreamFramesPerMinute>(http2_max_rst_stream_frames_per_minute.value()));
  }
  if (http2_max_continuation_frames_per_minute.has_value()) {
    actions.push_back(std::make_unique<HTTP2MaxContinuationFramesPerMinute>(http2_max_continuation_frames_per_minute.value()));
  }

  actions.push_back(std::make_unique<ServerMaxEarlyData>(server_max_early_data));
  actions.push_back(std::make_unique<SNI_IpAllow>(ip_allow, fqdn));
}

TsEnumDescriptor LEVEL_DESCRIPTOR = {
  {{"NONE", 0}, {"MODERATE", 1}, {"STRICT", 2}}
};
TsEnumDescriptor POLICY_DESCRIPTOR = {
  {{"DISABLED", 0}, {"PERMISSIVE", 1}, {"ENFORCED", 2}}
};
TsEnumDescriptor PROPERTIES_DESCRIPTOR = {
  {{"NONE", 0}, {"SIGNATURE", 0x1}, {"NAME", 0x2}, {"ALL", 0x3}}
};
TsEnumDescriptor TLS_PROTOCOLS_DESCRIPTOR = {
  {{"TLSv1", 0}, {"TLSv1_1", 1}, {"TLSv1_2", 2}, {"TLSv1_3", 3}}
};

std::set<std::string> valid_sni_config_keys = {TS_fqdn,
                                               TS_inbound_port_ranges,
                                               TS_verify_client,
                                               TS_verify_client_ca_certs,
                                               TS_verify_client_rpk_ca,
                                               TS_tunnel_route,
                                               TS_forward_route,
                                               TS_partial_blind_route,
                                               TS_tunnel_alpn,
                                               TS_tunnel_prewarm,
                                               TS_tunnel_prewarm_min,
                                               TS_tunnel_prewarm_max,
                                               TS_tunnel_prewarm_rate,
                                               TS_tunnel_prewarm_connect_timeout,
                                               TS_tunnel_prewarm_inactive_timeout,
                                               TS_tunnel_prewarm_srv,
                                               TS_verify_server_policy,
                                               TS_verify_server_properties,
                                               TS_client_cert,
                                               TS_client_key,
                                               TS_client_rpk_enabled,
                                               TS_verify_server_rpk_ca,
                                               TS_client_sni_policy,
                                               TS_server_cipher_suite,
#if TS_USE_TLS_SET_CIPHERSUITES
                                               TS_server_TLSv1_3_cipher_suites,
#endif
                                               TS_server_groups_list,
                                               TS_ssl_ticket_enabled,
                                               TS_ssl_ticket_number,
                                               TS_http2,
                                               TS_http2_buffer_water_mark,
                                               TS_http2_initial_window_size_in,
                                               TS_http2_max_settings_frames_per_minute,
                                               TS_http2_max_ping_frames_per_minute,
                                               TS_http2_max_priority_frames_per_minute,
                                               TS_http2_max_rst_stream_frames_per_minute,
                                               TS_http2_max_continuation_frames_per_minute,
                                               TS_quic,
                                               TS_ip_allow,
#if TS_USE_HELLO_CB
                                               TS_valid_tls_versions_in,
                                               TS_valid_tls_version_min_in,
                                               TS_valid_tls_version_max_in,
#endif
                                               TS_host_sni_policy,
                                               TS_server_max_early_data};

namespace YAML
{
template <> struct convert<YamlSNIConfig::Item> {
  static bool
  decode(const Node &node, YamlSNIConfig::Item &item)
  {
    for (const auto &elem : node) {
      if (std::none_of(valid_sni_config_keys.begin(), valid_sni_config_keys.end(),
                       [&elem](const std::string &s) { return s == elem.first.as<std::string>(); })) {
        Warning("unsupported key '%s' in SNI config", elem.first.as<std::string>().c_str());
      }
    }

    if (node[TS_fqdn]) {
      item.fqdn = node[TS_fqdn].as<std::string>();
    } else {
      return false; // servername must be present
    }

    if (node[TS_inbound_port_ranges]) {
      item.inbound_port_ranges = parse_inbound_port_ranges(node[TS_inbound_port_ranges]);
    } else {
      item.inbound_port_ranges.emplace_back(1, ts::MAX_PORT_VALUE);
    }
    if (node[TS_http2]) {
      item.offer_h2 = node[TS_http2].as<bool>();
    }
    if (node[TS_http2_buffer_water_mark]) {
      item.http2_buffer_water_mark = node[TS_http2_buffer_water_mark].as<int>();
    }
    if (node[TS_http2_initial_window_size_in]) {
      item.http2_initial_window_size_in = node[TS_http2_initial_window_size_in].as<int>();
    }
    if (node[TS_http2_max_settings_frames_per_minute]) {
      item.http2_max_settings_frames_per_minute = node[TS_http2_max_settings_frames_per_minute].as<int>();
    }
    if (node[TS_http2_max_ping_frames_per_minute]) {
      item.http2_max_ping_frames_per_minute = node[TS_http2_max_ping_frames_per_minute].as<int>();
    }
    if (node[TS_http2_max_priority_frames_per_minute]) {
      item.http2_max_priority_frames_per_minute = node[TS_http2_max_priority_frames_per_minute].as<int>();
    }
    if (node[TS_http2_max_rst_stream_frames_per_minute]) {
      item.http2_max_rst_stream_frames_per_minute = node[TS_http2_max_rst_stream_frames_per_minute].as<int>();
    }
    if (node[TS_http2_max_continuation_frames_per_minute]) {
      item.http2_max_continuation_frames_per_minute = node[TS_http2_max_continuation_frames_per_minute].as<int>();
    }
    if (node[TS_quic]) {
      item.offer_quic = node[TS_quic].as<bool>();
    }

    // enum
    if (node[TS_verify_client]) {
      auto value = node[TS_verify_client].as<std::string>();
      int  level = LEVEL_DESCRIPTOR.get(value);
      if (level < 0) {
        throw YAML::ParserException(node[TS_verify_client].Mark(), "unknown value \"" + value + "\"");
      }
      item.verify_client_level = static_cast<uint8_t>(level);
    }

    if (node[TS_verify_client_ca_certs]) {
#if !TS_HAS_VERIFY_CERT_STORE
      // TS was compiled with an older version of the OpenSSL interface, that doesn't have
      // SSL_set1_verify_cert_store().  We need this macro in order to set the CA certs for verifying clients
      // after the client sends the SNI server name.
      //
      throw YAML::ParserException(node[TS_verify_client_ca_certs].Mark(),
                                  std::string(TS_verify_client_ca_certs) + " requires features from OpenSSL 1.0.2 or later");
#else
      std::string file, dir;
      auto const &n = node[TS_verify_client_ca_certs];

      if (n.IsMap()) {
        for (const auto &elem : n) {
          std::string key = elem.first.as<std::string>();
          if ("file" == key) {
            if (!file.empty()) {
              throw YAML::ParserException(elem.first.Mark(), "duplicate key \"file\"");
            }
            file = elem.second.as<std::string>();

          } else if ("dir" == key) {
            if (!dir.empty()) {
              throw YAML::ParserException(elem.first.Mark(), "duplicate key \"dir\"");
            }
            dir = elem.second.as<std::string>();

          } else {
            throw YAML::ParserException(elem.first.Mark(), "unsupported key " + elem.first.as<std::string>());
          }
        }
      } else {
        // Value should be string scalar with file.
        //
        file = n.as<std::string>();
      }
      ink_assert(!(file.empty() && dir.empty()));

      if (!file.empty() && (file[0] != '/')) {
        file = RecConfigReadConfigDir() + '/' + file;
      }
      if (!dir.empty() && (dir[0] != '/')) {
        dir = RecConfigReadConfigDir() + '/' + dir;
      }
      item.verify_client_ca_file = std::move(file);
      item.verify_client_ca_dir  = std::move(dir);
#endif
    }

    if (node[TS_verify_client_rpk_ca]) {
      // Only the verify_client action applies the set, so without one it would be silently ignored.
      if (item.verify_client_level == 255) {
        throw YAML::ParserException(node[TS_verify_client_rpk_ca].Mark(),
                                    std::string(TS_verify_client_rpk_ca) + " requires " + TS_verify_client);
      }
#if !TS_USE_RPK
      // Ignoring it would leave the host trusting the global client CA, which this key replaces.
      throw YAML::ParserException(node[TS_verify_client_rpk_ca].Mark(),
                                  std::string(TS_verify_client_rpk_ca) + " requires RFC 7250 raw public key support");
#endif
      item.verify_client_rpk_ca = node[TS_verify_client_rpk_ca].as<std::string>();
    }

    if (node[TS_host_sni_policy]) {
      auto value           = node[TS_host_sni_policy].as<std::string>();
      int  policy          = POLICY_DESCRIPTOR.get(value);
      item.host_sni_policy = static_cast<uint8_t>(policy);
    }

    YamlSNIConfig::TunnelPreWarm t_prewarm          = YamlSNIConfig::TunnelPreWarm::UNSET;
    uint32_t                     t_min              = item.tunnel_prewarm_min;
    int32_t                      t_max              = item.tunnel_prewarm_max;
    double                       t_rate             = item.tunnel_prewarm_rate;
    uint32_t                     t_connect_timeout  = item.tunnel_prewarm_connect_timeout;
    uint32_t                     t_inactive_timeout = item.tunnel_prewarm_inactive_timeout;
    bool                         t_srv              = item.tunnel_prewarm_srv;

    if (node[TS_tunnel_prewarm]) {
      auto is_prewarm_enabled = node[TS_tunnel_prewarm].as<bool>();
      if (is_prewarm_enabled) {
        t_prewarm = YamlSNIConfig::TunnelPreWarm::ENABLED;
      } else {
        t_prewarm = YamlSNIConfig::TunnelPreWarm::DISABLED;
      }
    }
    if (node[TS_tunnel_prewarm_min]) {
      t_min = node[TS_tunnel_prewarm_min].as<uint32_t>();
    }
    if (node[TS_tunnel_prewarm_max]) {
      t_max = node[TS_tunnel_prewarm_max].as<int32_t>();
    }
    if (node[TS_tunnel_prewarm_rate]) {
      t_rate = node[TS_tunnel_prewarm_rate].as<double>();
    }
    if (node[TS_tunnel_prewarm_connect_timeout]) {
      t_connect_timeout = node[TS_tunnel_prewarm_connect_timeout].as<uint32_t>();
    }
    if (node[TS_tunnel_prewarm_inactive_timeout]) {
      t_inactive_timeout = node[TS_tunnel_prewarm_inactive_timeout].as<uint32_t>();
    }
    if (node[TS_tunnel_prewarm_srv]) {
      t_srv = node[TS_tunnel_prewarm_srv].as<bool>();
    }

    char const *route_key = nullptr;
    if (node[TS_tunnel_route]) {
      route_key        = TS_tunnel_route;
      item.tunnel_type = SNIRoutingType::BLIND;
    } else if (node[TS_forward_route]) {
      route_key                            = TS_forward_route;
      item.tunnel_type                     = SNIRoutingType::FORWARD;
      item.tunnel_prewarm                  = t_prewarm;
      item.tunnel_prewarm_min              = t_min;
      item.tunnel_prewarm_max              = t_max;
      item.tunnel_prewarm_rate             = t_rate;
      item.tunnel_prewarm_connect_timeout  = t_connect_timeout;
      item.tunnel_prewarm_inactive_timeout = t_inactive_timeout;
      item.tunnel_prewarm_srv              = t_srv;
    } else if (node[TS_partial_blind_route]) {
      route_key                            = TS_partial_blind_route;
      item.tunnel_type                     = SNIRoutingType::PARTIAL_BLIND;
      item.tunnel_prewarm                  = t_prewarm;
      item.tunnel_prewarm_min              = t_min;
      item.tunnel_prewarm_max              = t_max;
      item.tunnel_prewarm_rate             = t_rate;
      item.tunnel_prewarm_connect_timeout  = t_connect_timeout;
      item.tunnel_prewarm_inactive_timeout = t_inactive_timeout;
      item.tunnel_prewarm_srv              = t_srv;

      if (node[TS_tunnel_alpn]) {
        load_tunnel_alpn(item.tunnel_alpn, node[TS_tunnel_alpn]);
      }
    }
    // A route key sets the routing type whatever its value, and an empty destination installs no
    // route, so the destination is checked whenever the key is present.
    if (route_key != nullptr) {
      const YAML::Node route = node[route_key];
      // yaml-cpp reads a null value as the string "null", which would load as a host name, and gives
      // a value tagged !!null back as a string of the text after the tag, so the tag is checked too.
      if (route.IsNull() || route.Tag() == ts::Yaml::YAML_NULL_TAG_URI) {
        throw YAML::ParserException(route.Mark(), "fqdn \"" + item.fqdn + "\": " + route_key + " has no tunnel destination");
      }
      item.tunnel_destination = route.as<std::string>();
      check_tunnel_port(route, item.fqdn, item.tunnel_destination);
    }

    if (node[TS_verify_server_policy]) {
      auto value  = node[TS_verify_server_policy].as<std::string>();
      int  policy = POLICY_DESCRIPTOR.get(value);
      if (policy < 0) {
        throw YAML::ParserException(node[TS_verify_server_policy].Mark(), "unknown value \"" + value + "\"");
      }
      item.verify_server_policy = static_cast<YamlSNIConfig::Policy>(policy);
    }

    if (node[TS_verify_server_properties]) {
      auto value      = node[TS_verify_server_properties].as<std::string>();
      int  properties = PROPERTIES_DESCRIPTOR.get(value);
      if (properties < 0) {
        throw YAML::ParserException(node[TS_verify_server_properties].Mark(), "unknown value \"" + value + "\"");
      }
      item.verify_server_properties = static_cast<YamlSNIConfig::Property>(properties);
    }

    if (node[TS_client_cert]) {
      item.client_cert = node[TS_client_cert].as<std::string>();
    }
    if (node[TS_client_key]) {
      item.client_key = node[TS_client_key].as<std::string>();
    }
    if (node[TS_client_rpk_enabled]) {
      item.client_rpk_enabled = node[TS_client_rpk_enabled].as<bool>();
    }
    if (node[TS_verify_server_rpk_ca]) {
      item.verify_server_rpk_ca = node[TS_verify_server_rpk_ca].as<std::string>();
    }
#if !TS_USE_RPK
    if (item.client_rpk_enabled || !item.verify_server_rpk_ca.empty()) {
      Warning("sni.yaml: this build has no RFC 7250 raw public key support, so client_rpk_enabled and verify_server_rpk_ca do "
              "not apply for fqdn '%s'",
              item.fqdn.empty() ? "*" : item.fqdn.c_str());
    }
#endif
    if (node[TS_client_sni_policy]) {
      item.client_sni_policy = node[TS_client_sni_policy].as<std::string>();
    }
    if (node[TS_server_cipher_suite]) {
      item.server_cipher_suite = node[TS_server_cipher_suite].as<std::string>();
    }
    if (node[TS_server_TLSv1_3_cipher_suites]) {
      item.server_TLSv1_3_cipher_suites = node[TS_server_TLSv1_3_cipher_suites].as<std::string>();
    }
    if (node[TS_server_groups_list]) {
      item.server_groups_list = node[TS_server_groups_list].as<std::string>();
    }
    if (node[TS_ssl_ticket_enabled]) {
      item.ssl_ticket_enabled = node[TS_ssl_ticket_enabled].as<int>();
    }
    if (node[TS_ssl_ticket_number]) {
      item.ssl_ticket_number = node[TS_ssl_ticket_number].as<int>();
    }
    if (node[TS_ip_allow]) {
      item.ip_allow = node[TS_ip_allow].as<std::string>();
      // Without this check, a list that cannot be used would only be noticed by the clients that it lets in or keeps out.
      swoc::IPRangeSet ip_addrs;
      if (auto const errata = SNI_IpAllow::load(item.ip_allow, ip_addrs); !errata.is_ok()) {
        std::string msg;
        throw YAML::ParserException(node[TS_ip_allow].Mark(), swoc::bwprint(msg, "\"ip_allow\": {}", errata.front().text()));
      }
    }
    if (node[TS_valid_tls_versions_in]) {
      for (unsigned int i = 0; i < node[TS_valid_tls_versions_in].size(); i++) {
        auto value    = node[TS_valid_tls_versions_in][i].as<std::string>();
        int  protocol = TLS_PROTOCOLS_DESCRIPTOR.get(value);
        item.EnableProtocol(static_cast<YamlSNIConfig::TLSProtocol>(protocol));
      }
    }
    if (node[TS_valid_tls_version_min_in]) {
      item.valid_tls_version_min_in = TLS_PROTOCOLS_DESCRIPTOR.get(node[TS_valid_tls_version_min_in].as<std::string>());
    }
    if (node[TS_valid_tls_version_max_in]) {
      item.valid_tls_version_max_in = TLS_PROTOCOLS_DESCRIPTOR.get(node[TS_valid_tls_version_max_in].as<std::string>());
    }

    if (node[TS_server_max_early_data]) {
      item.server_max_early_data = node[TS_server_max_early_data].as<uint32_t>();
    } else {
      item.server_max_early_data = SSLConfigParams::server_max_early_data;
    }

    return true;
  }

  static std::vector<ts::port_range_t>
  parse_inbound_port_ranges(Node const &port_ranges)
  {
    std::vector<ts::port_range_t> result;
    if (port_ranges.IsSequence()) {
      for (Node const &port_range : port_ranges) {
        result.emplace_back(parse_single_inbound_port_range(port_range, port_range.Scalar()));
      }
    } else {
      result.emplace_back(parse_single_inbound_port_range(port_ranges, port_ranges.Scalar()));
    }

    return result;
  }

  static ts::port_range_t
  parse_single_inbound_port_range(Node const &node, swoc::TextView port_view)
  {
    auto min{port_view.split_prefix_at('-')};
    if (!min) {
      min = port_view;
    }
    auto max{port_view};

    swoc::TextView parsed_min;
    auto           min_port{swoc::svtoi(min, &parsed_min)};
    swoc::TextView parsed_max;
    auto           max_port{swoc::svtoi(max, &parsed_max)};
    if (parsed_min != min || min_port < 1 || parsed_max != max || max_port > std::numeric_limits<in_port_t>::max() ||
        max_port < min_port) {
      throw YAML::ParserException(node.Mark(), swoc::bwprint(ts::bw_dbg, "bad port range: {}-{}", min, max));
    }

    return {static_cast<in_port_t>(min_port), static_cast<in_port_t>(max_port)};
  }
};
} // namespace YAML

// Initialize the static TunnelDestination::fix_destination.
std::array<std::function<std::string(std::string_view,            // destination view
                                     size_t,                      // The start position for any relevant tunnel_route variable.
                                     const ActionItem::Context &, // Context
                                     NetVConnection *,            // Net vc to get the port.
                                     bool &                       // Whether the port is derived from information on the wire.
                                     )>,
           TunnelDestination::OpId::MAX>
  TunnelDestination::fix_destination = {

    // Replace wildcards with matched groups.
    [](std::string_view destination, size_t /* var_start_pos ATS_UNUSED */, const Context &ctx, NetVConnection *,
       bool &port_is_dynamic) -> std::string {
      port_is_dynamic = false;
      if ((destination.find_first_of('$') != std::string::npos) && ctx._fqdn_wildcard_captured_groups) {
        auto const fixed_dst =
          TunnelDestination::replace_match_groups(destination, *ctx._fqdn_wildcard_captured_groups, port_is_dynamic);
        return fixed_dst;
      }
      return {};
    },

    // Use local port for the tunnel.
    [](std::string_view destination, size_t var_start_pos, const Context & /* ctx ATS_UNUSED */, NetVConnection *vc,
       bool &port_is_dynamic) -> std::string {
      port_is_dynamic = true;
      if (vc) {
        if (var_start_pos != std::string::npos) {
          const auto  local_port = vc->get_local_port();
          std::string dst{destination.substr(0, var_start_pos)};
          dst += std::to_string(local_port);
          return dst;
        }
      }
      return {};
    },

    // Use the Proxy Protocol port for the tunnel.
    [](std::string_view destination, size_t var_start_pos, const Context & /* ctx ATS_UNUSED */, NetVConnection *vc,
       bool &port_is_dynamic) -> std::string {
      port_is_dynamic = true;
      if (vc) {
        if (var_start_pos != std::string::npos) {
          const auto  local_port = vc->get_proxy_protocol_dst_port();
          std::string dst{destination.substr(0, var_start_pos)};
          if (local_port == 0) {
            // A connection with no Proxy Protocol header, or with one whose port is 0, has no port
            // to fill in. Drop the port separator too, so that the tunnel falls back to the inbound
            // port.
            if (!dst.empty() && dst.back() == ':') {
              dst.pop_back();
            }
            return dst;
          }
          dst += std::to_string(local_port);
          return dst;
        }
      }
      return {};
    },
};
