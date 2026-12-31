/** @file

  Cache hosting configuration parsing and marshalling.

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

#include <string>
#include <string_view>
#include <vector>

#include "config/config_result.h"

namespace config
{

/** How a hosting rule's name is compared with the origin host name. */
enum class HostingMatchType {
  HOST_NAME,   ///< The origin host name equals the rule's name.
  DOMAIN_NAME, ///< The origin host name is the rule's name or a subdomain of it.
};

/**
 * One hosting.yaml rule: content from a matching origin is stored only in
 * the listed volumes.
 */
struct HostingRule {
  HostingMatchType match = HostingMatchType::HOST_NAME;
  std::string      name;     ///< Host name or domain the rule matches.
  std::vector<int> volumes;  ///< storage.yaml volume ids, in configured order.
  int              line = 0; ///< 1-based line of the rule in its source file, for diagnostics.
};

/**
 * The parsed hosting configuration.
 *
 * When @a has_default is false and @a rules is empty, every volume of the
 * cache type serves all origins. When @a has_default is false but there are
 * rules, unmatched origins have no volume, which disables caching for them.
 */
struct HostingConfig {
  bool                     has_default = false;
  std::vector<int>         default_volumes; ///< Volumes for origins that no rule matches.
  std::vector<HostingRule> rules;
};

/**
 * Parse a comma separated list of volume ids such as "1,2,3".
 *
 * This is the form legacy hosting.config lines and the remap @@volume=
 * directive use. Each id must be in [1, 255].
 *
 * @param[in] text The list to parse.
 * @return The volume ids, or errors describing why @a text is not a valid list.
 */
ConfigResult<std::vector<int>> parse_volume_list(std::string_view text);

/**
 * Parser for hosting.yaml and the legacy hosting.config.
 *
 * traffic_server reads only hosting.yaml. The legacy parser exists so that
 * traffic_ctl can convert an operator's hosting.config.
 */
class HostingParser
{
public:
  /**
   * Parse a hosting configuration file.
   *
   * Files ending in ".config" are parsed as legacy hosting.config; all other
   * files are parsed as hosting.yaml.
   *
   * @param[in] filename Path to the configuration file.
   * @return The parsed configuration, or errors. A missing file sets
   *   ConfigResult::file_not_found.
   */
  ConfigResult<HostingConfig> parse(std::string const &filename);

  /**
   * Parse hosting.yaml content.
   *
   * @param[in] content The YAML document.
   * @return The parsed configuration, or errors naming the offending line.
   */
  ConfigResult<HostingConfig> parse_content(std::string_view content);

  /**
   * Parse legacy hosting.config content.
   *
   * Each non-blank, non-comment line has the form
   * "hostname=HOST volume=N[,N...]" or "domain=DOMAIN volume=N[,N...]".
   * A host or domain of "*" names the default volumes.
   *
   * @param[in] content The legacy hosting.config content.
   * @return The parsed configuration, or errors naming the offending line.
   */
  ConfigResult<HostingConfig> parse_legacy_content(std::string_view content);
};

/** Serializes a hosting configuration as hosting.yaml. */
class HostingMarshaller
{
public:
  /**
   * Serialize configuration to hosting.yaml.
   *
   * @param[in] config The configuration to serialize.
   * @return The hosting.yaml document.
   */
  std::string to_yaml(HostingConfig const &config);
};

} // namespace config
