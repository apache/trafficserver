/** @file

  A brief file description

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

/*************************** -*- Mod: C++ -*- ******************************
  SSLSNIConfig.h
   Created On      : 05/02/2017

   Description:
   SNI based Configuration in ATS
 ****************************************************************************/
#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <string_view>
#include <strings.h>
#include <memory>
#include <atomic>

#include "tsutil/ts_ip.h"
#include "tsutil/Regex.h"

#include "iocore/eventsystem/ConfigProcessor.h"
#include "iocore/net/SNIActionItem.h"
#include "iocore/net/SSLTypes.h"
#include "iocore/net/YamlSNIConfig.h"
#include "mgmt/config/ConfigContext.h"

#include <functional>

// Properties for the next hop server
struct NextHopProperty {
  std::string client_cert_file;           // full path to client cert file for lookup
  std::string client_key_file;            // full path to client key file for lookup
  bool        client_rpk_enabled = false; // offer an RFC 7250 raw public key (derived from the configured client
                                          // cert/key) alongside X.509 when connecting to this next hop
  std::string verify_server_rpk_ca_file;  // full path to the PEM of trusted next-hop raw public keys to pin against
  // Parsed once at config load rather than re-parsed from disk on every outbound handshake to
  // this next hop.
  std::shared_ptr<const SSLRPKUtils::TrustedKeySet> verify_server_rpk_ca;
  // Identity of the set above, so a cached origin session cannot be resumed under a different one.
  std::string             verify_server_rpk_ca_digest;
  YamlSNIConfig::Policy   verify_server_policy     = YamlSNIConfig::Policy::UNSET;   // whether to verify the next hop
  YamlSNIConfig::Property verify_server_properties = YamlSNIConfig::Property::UNSET; // what to verify on the next hop
};

using ActionVector = std::vector<std::unique_ptr<ActionItem>>;

struct NamedElement {
  NamedElement() {}

  NamedElement(NamedElement const &other)            = delete;
  NamedElement &operator=(NamedElement const &other) = delete;
  NamedElement(NamedElement &&other);
  NamedElement &operator=(NamedElement &&other);
  ~NamedElement() = default;

  void set_glob_name(std::string name);
  void set_regex_name(const std::string &regex_name);

  std::vector<ts::port_range_t> inbound_port_ranges;

  Regex match;

  uint32_t rank = 0; ///< order of the config. smaller is higher.
};

struct ActionElement : public NamedElement {
  ActionVector actions;
};

struct NextHopItem : public NamedElement {
  NextHopProperty prop;
};

class SNIConfigParams : public ConfigInfo
{
public:
  SNIConfigParams() = default;
  ~SNIConfigParams() override;

  const NextHopProperty *get_property_config(std::string_view servername) const;
  bool                   initialize(ConfigContext ctx = {});
  bool                   initialize(const std::string &sni_filename, ConfigContext ctx = {});
  /** Walk sni.yaml config and populate sni_action_list
      @return 0 for success, 1 is failure
   */
  bool                                                 load_sni_config();
  std::pair<const ActionVector *, ActionItem::Context> get(std::string_view servername, uint16_t dest_incoming_port) const;

  std::unordered_multimap<std::string, ActionElement> sni_action_map;  ///< for exact fqdn matching
  std::vector<ActionElement>                          sni_action_list; ///< for regex fqdn matching
  std::vector<NextHopItem>                            next_hop_list;
  YamlSNIConfig                                       yaml_sni;

  /// Identifies this snapshot among all those loaded in the process, so that state derived from it,
  /// such as an origin connection's next-hop entry, can be recognized as stale after a reload. Never zero.
  uint64_t const generation = ++_generation_counter;

private:
  static inline std::atomic<uint64_t> _generation_counter{0};

  bool set_next_hop_properties(YamlSNIConfig::Item const &item);
  bool load_certs_if_client_cert_specified(YamlSNIConfig::Item const &item, NextHopItem &nps);
};

class SNIConfig
{
public:
  /// The ConfigProcessor slot acquire() reads.
  static unsigned config_id();
  using scoped_config = ConfigProcessor::scoped_config<SNIConfig, SNIConfigParams>;

  static void startup();
  /** Loads sni.yaml and swap into place if successful
      @return 0 for success, 1 is failure
   */
  static int              reconfigure(ConfigContext ctx = {});
  static SNIConfigParams *acquire();
  static void             release(SNIConfigParams *params);

  /**
   * Sets a callback to be invoked when the SNIConfig is reconfigured.
   *
   * This is used to reconfigure the pre-warm manager on SNI reload.
   */
  static void set_on_reconfigure_callback(std::function<void()> cb);

private:
  static int _configid;
};
