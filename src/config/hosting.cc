/** @file

  Cache hosting configuration parsing and marshalling implementation.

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

#include "config/hosting.h"

#include <cctype>
#include <cerrno>
#include <set>
#include <string>
#include <utility>

#include <yaml-cpp/yaml.h>

#include "swoc/TextView.h"
#include "swoc/swoc_file.h"
#include "tsutil/ts_diag_levels.h"

namespace
{

constexpr swoc::Errata::Severity ERRATA_ERROR_SEV{static_cast<swoc::Errata::severity_type>(DL_Error)};

constexpr int MIN_VOLUME_ID = 1;
constexpr int MAX_VOLUME_ID = 255;

constexpr std::string_view KEY_HOSTING  = "hosting";
constexpr std::string_view KEY_DEFAULT  = "default";
constexpr std::string_view KEY_RULES    = "rules";
constexpr std::string_view KEY_HOSTNAME = "hostname";
constexpr std::string_view KEY_DOMAIN   = "domain";
constexpr std::string_view KEY_VOLUMES  = "volumes";

// The legacy hosting.config spells the volume list key in the singular.
constexpr std::string_view LEGACY_KEY_VOLUME = "volume";

// The legacy spelling for the default volumes is a host or domain of "*".
constexpr std::string_view WILDCARD_NAME = "*";

constexpr int DECIMAL = 10;

bool
iequals(std::string_view lhs, std::string_view rhs)
{
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(lhs[i])) != std::tolower(static_cast<unsigned char>(rhs[i]))) {
      return false;
    }
  }
  return true;
}

int
line_of(YAML::Node const &node)
{
  return node.Mark().line + 1;
}

/// Records a duplicate host or domain rule as an error.  Names compare case insensitively, as the host matcher does.
class DuplicateRuleTracker
{
public:
  void
  check(config::HostingRule const &rule, swoc::Errata &errata)
  {
    std::string key{rule.match == config::HostingMatchType::DOMAIN_NAME ? "d:" : "h:"};

    for (char const c : rule.name) {
      key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (!m_seen.insert(std::move(key)).second) {
      errata.note(ERRATA_ERROR_SEV, "duplicate {} '{}' at line {}",
                  rule.match == config::HostingMatchType::DOMAIN_NAME ? KEY_DOMAIN : KEY_HOSTNAME, rule.name, rule.line);
    }
  }

private:
  std::set<std::string> m_seen;
};

/// Appends @a id to @a volumes unless it is out of range or already listed.
void
add_volume_id(int id, int line, std::vector<int> &volumes, swoc::Errata &errata)
{
  if (id < MIN_VOLUME_ID || id > MAX_VOLUME_ID) {
    errata.note(ERRATA_ERROR_SEV, "volume {} out of range [{},{}] at line {}", id, MIN_VOLUME_ID, MAX_VOLUME_ID, line);
    return;
  }
  for (int const existing : volumes) {
    if (existing == id) {
      errata.note(ERRATA_ERROR_SEV, "volume {} listed more than once at line {}", id, line);
      return;
    }
  }
  volumes.push_back(id);
}

/// Parses a hosting.yaml "volumes" value: a single id or a sequence of ids.
std::vector<int>
parse_yaml_volumes(YAML::Node const &node, swoc::Errata &errata)
{
  std::vector<int> volumes;
  auto const       parse_one = [&](YAML::Node const &item) {
    int id = 0;

    if (!item.IsScalar() || !YAML::convert<int>::decode(item, id)) {
      errata.note(ERRATA_ERROR_SEV, "volume ids must be integers at line {}", line_of(item));
      return;
    }
    add_volume_id(id, line_of(item), volumes, errata);
  };

  if (node.IsSequence()) {
    for (auto const &item : node) {
      parse_one(item);
    }
  } else if (node.IsScalar()) {
    parse_one(node);
  } else {
    errata.note(ERRATA_ERROR_SEV, "'{}' must be a volume id or a list of volume ids at line {}", KEY_VOLUMES, line_of(node));
    return volumes;
  }

  if (volumes.empty() && errata.is_ok()) {
    errata.note(ERRATA_ERROR_SEV, "'{}' lists no volumes at line {}", KEY_VOLUMES, line_of(node));
  }
  return volumes;
}

/// Reports every key of @a node that is not in @a allowed.
void
check_keys(YAML::Node const &node, std::initializer_list<std::string_view> allowed, std::string_view where, swoc::Errata &errata)
{
  for (auto const &item : node) {
    auto const key = item.first.as<std::string>();
    bool       ok  = false;

    for (auto const a : allowed) {
      if (key == a) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      errata.note(ERRATA_ERROR_SEV, "unknown key '{}' in {} at line {}", key, where, line_of(item.first));
    }
  }
}

config::HostingRule
parse_yaml_rule(YAML::Node const &node, swoc::Errata &errata)
{
  config::HostingRule rule;

  rule.line = line_of(node);
  if (!node.IsMap()) {
    errata.note(ERRATA_ERROR_SEV, "each entry in '{}.{}' must be a map at line {}", KEY_HOSTING, KEY_RULES, rule.line);
    return rule;
  }
  check_keys(node, {KEY_HOSTNAME, KEY_DOMAIN, KEY_VOLUMES}, "a hosting rule", errata);

  YAML::Node const hostname = node[std::string{KEY_HOSTNAME}];
  YAML::Node const domain   = node[std::string{KEY_DOMAIN}];

  if (hostname && domain) {
    errata.note(ERRATA_ERROR_SEV, "a hosting rule has both '{}' and '{}' at line {}", KEY_HOSTNAME, KEY_DOMAIN, rule.line);
    return rule;
  }
  if (!hostname && !domain) {
    errata.note(ERRATA_ERROR_SEV, "a hosting rule needs '{}' or '{}' at line {}", KEY_HOSTNAME, KEY_DOMAIN, rule.line);
    return rule;
  }

  YAML::Node const &name_node = hostname ? hostname : domain;

  rule.match = hostname ? config::HostingMatchType::HOST_NAME : config::HostingMatchType::DOMAIN_NAME;
  if (!name_node.IsScalar() || name_node.Scalar().empty()) {
    errata.note(ERRATA_ERROR_SEV, "'{}' must be a non-empty string at line {}", hostname ? KEY_HOSTNAME : KEY_DOMAIN,
                line_of(name_node));
    return rule;
  }
  rule.name = name_node.Scalar();
  if (rule.name == WILDCARD_NAME) {
    errata.note(ERRATA_ERROR_SEV, "'{}' at line {} is not a host name; list the volumes for unmatched origins under '{}.{}'",
                rule.name, rule.line, KEY_HOSTING, KEY_DEFAULT);
    return rule;
  }

  YAML::Node const volumes = node[std::string{KEY_VOLUMES}];

  if (!volumes) {
    errata.note(ERRATA_ERROR_SEV, "a hosting rule needs '{}' at line {}", KEY_VOLUMES, rule.line);
    return rule;
  }
  rule.volumes = parse_yaml_volumes(volumes, errata);
  return rule;
}

void
emit_volumes(YAML::Emitter &yaml, std::vector<int> const &volumes)
{
  yaml << YAML::Key << std::string{KEY_VOLUMES} << YAML::Value << YAML::Flow << YAML::BeginSeq;
  for (int const id : volumes) {
    yaml << id;
  }
  yaml << YAML::EndSeq;
}

/// Strips one pair of double quotes, which the legacy line parser allowed around values.
swoc::TextView
unquote(swoc::TextView value)
{
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    value.remove_prefix(1).remove_suffix(1);
  }
  return value;
}

} // namespace

namespace config
{

ConfigResult<std::vector<int>>
parse_volume_list(std::string_view text)
{
  ConfigResult<std::vector<int>> result;
  swoc::TextView                 list{text};

  if (list.trim_if(&isspace).empty()) {
    result.errata.note(ERRATA_ERROR_SEV, "empty volume list");
    return result;
  }
  if (list.back() == ',') {
    result.errata.note(ERRATA_ERROR_SEV, "volume list '{}' ends with a comma", text);
    return result;
  }
  while (!list.empty()) {
    swoc::TextView const token = list.take_prefix_at(',').trim_if(&isspace);
    swoc::TextView       parsed;
    auto const           id = swoc::svtoi(token, &parsed, DECIMAL);

    if (token.empty() || parsed.size() != token.size()) {
      result.errata.note(ERRATA_ERROR_SEV, "'{}' is not a volume id", token);
      return result;
    }
    if (id < MIN_VOLUME_ID || id > MAX_VOLUME_ID) {
      result.errata.note(ERRATA_ERROR_SEV, "volume {} out of range [{},{}]", id, MIN_VOLUME_ID, MAX_VOLUME_ID);
      return result;
    }
    result.value.push_back(static_cast<int>(id));
  }
  return result;
}

ConfigResult<HostingConfig>
HostingParser::parse(std::string const &filename)
{
  std::error_code ec;
  std::string     content = swoc::file::load(filename, ec);

  if (ec) {
    ConfigResult<HostingConfig> result;

    result.file_not_found = ec.value() == ENOENT;
    result.errata.note(ERRATA_ERROR_SEV, "cannot read hosting configuration '{}' - {}", filename, ec);
    return result;
  }
  if (swoc::TextView{filename}.ends_with(".config")) {
    return parse_legacy_content(content);
  }
  return parse_content(content);
}

ConfigResult<HostingConfig>
HostingParser::parse_content(std::string_view content)
{
  ConfigResult<HostingConfig> result;
  swoc::Errata               &errata = result.errata;

  try {
    YAML::Node const root = YAML::Load(std::string{content});

    if (root.IsNull()) {
      return result;
    }
    if (!root.IsMap() || !root[std::string{KEY_HOSTING}]) {
      errata.note(ERRATA_ERROR_SEV,
                  "expected a top-level '{}' node; hosting.config lines are not read, convert them with "
                  "'traffic_ctl config convert hosting'",
                  KEY_HOSTING);
      return result;
    }

    YAML::Node const hosting = root[std::string{KEY_HOSTING}];

    if (hosting.IsNull()) {
      return result;
    }
    if (!hosting.IsMap()) {
      errata.note(ERRATA_ERROR_SEV, "'{}' must be a map at line {}", KEY_HOSTING, line_of(hosting));
      return result;
    }
    check_keys(hosting, {KEY_DEFAULT, KEY_RULES}, KEY_HOSTING, errata);

    if (YAML::Node const def = hosting[std::string{KEY_DEFAULT}]; def) {
      if (!def.IsMap()) {
        errata.note(ERRATA_ERROR_SEV, "'{}.{}' must be a map at line {}", KEY_HOSTING, KEY_DEFAULT, line_of(def));
      } else {
        check_keys(def, {KEY_VOLUMES}, "hosting.default", errata);
        if (YAML::Node const volumes = def[std::string{KEY_VOLUMES}]; volumes) {
          result.value.has_default     = true;
          result.value.default_volumes = parse_yaml_volumes(volumes, errata);
        } else {
          errata.note(ERRATA_ERROR_SEV, "'{}.{}' needs '{}' at line {}", KEY_HOSTING, KEY_DEFAULT, KEY_VOLUMES, line_of(def));
        }
      }
    }

    if (YAML::Node const rules = hosting[std::string{KEY_RULES}]; rules && !rules.IsNull()) {
      if (!rules.IsSequence()) {
        errata.note(ERRATA_ERROR_SEV, "'{}.{}' must be a list at line {}", KEY_HOSTING, KEY_RULES, line_of(rules));
        return result;
      }

      DuplicateRuleTracker duplicates;

      for (auto const &node : rules) {
        HostingRule rule = parse_yaml_rule(node, errata);

        if (!rule.name.empty()) {
          duplicates.check(rule, errata);
        }
        result.value.rules.push_back(std::move(rule));
      }
    }
  } catch (YAML::Exception const &e) {
    errata.note(ERRATA_ERROR_SEV, "YAML error at line {}: {}", e.mark.line + 1, e.msg);
  }
  return result;
}

ConfigResult<HostingConfig>
HostingParser::parse_legacy_content(std::string_view content)
{
  ConfigResult<HostingConfig> result;
  swoc::Errata               &errata = result.errata;
  swoc::TextView              text{content};
  DuplicateRuleTracker        duplicates;
  int                         line_no = 0;

  while (!text.empty()) {
    swoc::TextView line = text.take_prefix_at('\n').trim_if(&isspace);

    ++line_no;
    if (line.empty() || line.front() == '#') {
      continue;
    }

    HostingRule    rule;
    swoc::TextView name;
    swoc::TextView volume_list;
    bool           have_name   = false;
    bool           have_volume = false;
    bool           line_ok     = true;

    rule.line = line_no;
    while (line_ok && !line.ltrim_if(&isspace).empty()) {
      swoc::TextView token = line.take_prefix_if(&isspace);
      swoc::TextView key   = token.take_prefix_at('=');

      // With no '=' the whole token is taken as the key, leaving no value.
      if (token.empty()) {
        errata.note(ERRATA_ERROR_SEV, "expected key=value but found '{}' at line {}", key, line_no);
        line_ok = false;
        break;
      }

      swoc::TextView const value = unquote(token);

      if (iequals(key, KEY_HOSTNAME) || iequals(key, KEY_DOMAIN)) {
        if (have_name) {
          errata.note(ERRATA_ERROR_SEV, "more than one '{}' or '{}' at line {}", KEY_HOSTNAME, KEY_DOMAIN, line_no);
          line_ok = false;
          break;
        }
        have_name  = true;
        rule.match = iequals(key, KEY_DOMAIN) ? HostingMatchType::DOMAIN_NAME : HostingMatchType::HOST_NAME;
        name       = value;
      } else if (iequals(key, LEGACY_KEY_VOLUME)) {
        if (have_volume) {
          errata.note(ERRATA_ERROR_SEV, "more than one '{}' at line {}", LEGACY_KEY_VOLUME, line_no);
          line_ok = false;
          break;
        }
        have_volume = true;
        volume_list = value;
      } else {
        errata.note(ERRATA_ERROR_SEV, "unknown key '{}' at line {}", key, line_no);
        line_ok = false;
        break;
      }
    }
    if (!line_ok) {
      continue;
    }
    if (!have_name || name.empty()) {
      errata.note(ERRATA_ERROR_SEV, "missing '{}' or '{}' at line {}", KEY_HOSTNAME, KEY_DOMAIN, line_no);
      continue;
    }
    if (!have_volume) {
      errata.note(ERRATA_ERROR_SEV, "missing '{}' at line {}", LEGACY_KEY_VOLUME, line_no);
      continue;
    }

    auto volumes = parse_volume_list(volume_list);

    if (!volumes.ok()) {
      for (auto const &annotation : volumes.errata) {
        errata.note(ERRATA_ERROR_SEV, "{} at line {}", annotation.text(), line_no);
      }
      continue;
    }

    std::vector<int> unique_volumes;

    for (int const id : volumes.value) {
      add_volume_id(id, line_no, unique_volumes, errata);
    }

    if (name == WILDCARD_NAME) {
      if (result.value.has_default) {
        errata.note(ERRATA_ERROR_SEV, "the default volumes ('{}') are given more than once at line {}", WILDCARD_NAME, line_no);
        continue;
      }
      result.value.has_default     = true;
      result.value.default_volumes = std::move(unique_volumes);
      continue;
    }

    rule.name    = std::string{name};
    rule.volumes = std::move(unique_volumes);
    duplicates.check(rule, errata);
    result.value.rules.push_back(std::move(rule));
  }
  return result;
}

std::string
HostingMarshaller::to_yaml(HostingConfig const &config)
{
  YAML::Emitter yaml;

  yaml << YAML::BeginMap << YAML::Key << std::string{KEY_HOSTING} << YAML::Value;
  if (!config.has_default && config.rules.empty()) {
    // Block style would put the empty map on a line of its own.
    yaml << YAML::Flow;
  }
  yaml << YAML::BeginMap;

  if (config.has_default) {
    yaml << YAML::Key << std::string{KEY_DEFAULT} << YAML::Value << YAML::BeginMap;
    emit_volumes(yaml, config.default_volumes);
    yaml << YAML::EndMap;
  }

  if (!config.rules.empty()) {
    yaml << YAML::Key << std::string{KEY_RULES} << YAML::Value << YAML::BeginSeq;
  }
  for (auto const &rule : config.rules) {
    yaml << YAML::BeginMap;
    yaml << YAML::Key << std::string{rule.match == HostingMatchType::DOMAIN_NAME ? KEY_DOMAIN : KEY_HOSTNAME} << YAML::Value
         << rule.name;
    emit_volumes(yaml, rule.volumes);
    yaml << YAML::EndMap;
  }
  if (!config.rules.empty()) {
    yaml << YAML::EndSeq;
  }

  yaml << YAML::EndMap << YAML::EndMap;
  return yaml.c_str();
}

} // namespace config
