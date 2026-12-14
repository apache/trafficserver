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

/*****************************************************************************
 *
 *  CacheControl.cc - Implementation to Cache Control system
 *
 *
 ****************************************************************************/

#include <sys/types.h>

#include <string>
#include <string_view>

#include "config/cache.h"
#include "tscore/Filenames.h"
#include "proxy/CacheControl.h"
#include "proxy/ControlMatcher.h"
#include "mgmt/config/ConfigContextDiags.h"
#include "mgmt/config/ConfigRegistry.h"
#include "proxy/http/HttpConfig.h"

using CC_table = ControlMatcher<CacheControlRecord, CacheControlResult>;

namespace
{
const char     modulePrefix[]                  = "[CacheControl]";
constexpr char CACHE_CONTROL_FILENAME_RECORD[] = "proxy.config.cache.control.filename";

#define TWEAK_CACHE_RESPONSES_TO_COOKIES "cache-responses-to-cookies"

Ptr<ProxyMutex> reconfig_mutex;

DbgCtl dbg_ctl_v_http3{"v_http3"};
DbgCtl dbg_ctl_http3{"http3"};
DbgCtl dbg_ctl_cache_control{"cache_control"};

std::string
quote_matcher_value(std::string_view value)
{
  std::string result{"\""};

  for (char c : value) {
    if (c == '\\' || c == '"') {
      result.push_back('\\');
    }
    result.push_back(c);
  }
  result.push_back('"');
  return result;
}

void
append_matcher_pair(std::string &line, std::string_view key, std::string_view value)
{
  if (!line.empty()) {
    line.push_back(' ');
  }
  line.append(key);
  line.push_back('=');
  line.append(quote_matcher_value(value));
}

void
append_optional_match(std::string &line, std::string_view key, std::optional<std::string> const &value)
{
  if (value) {
    append_matcher_pair(line, key, *value);
  }
}

std::string
build_matcher_config(config::CacheConfig const &config)
{
  std::string matcher_config;

  for (auto const &rule : config) {
    std::string line;

    append_optional_match(line, "dest_host", rule.match.dest_host);
    append_optional_match(line, "dest_domain", rule.match.dest_domain);
    append_optional_match(line, "dest_ip", rule.match.dest_ip);
    append_optional_match(line, "url", rule.match.url);
    append_optional_match(line, "url_regex", rule.match.url_regex);
    append_optional_match(line, "host_regex", rule.match.host_regex);
    append_optional_match(line, "port", rule.match.port);
    append_optional_match(line, "scheme", rule.match.scheme);
    append_optional_match(line, "prefix", rule.match.prefix);
    append_optional_match(line, "suffix", rule.match.suffix);
    append_optional_match(line, "method", rule.match.method);
    append_optional_match(line, "time", rule.match.time);
    append_optional_match(line, "src_ip", rule.match.src_ip);
    append_optional_match(line, "iport", rule.match.incoming_port);
    append_optional_match(line, "tag", rule.match.tag);
    if (rule.match.internal.has_value()) {
      append_matcher_pair(line, "internal", *rule.match.internal ? "true" : "false");
    }
    if (rule.match.primary_count() == 0) {
      append_matcher_pair(line, "url_regex", ".*");
    }

    if (rule.action.cache) {
      append_matcher_pair(line, "yaml_cache", *rule.action.cache == config::CacheMode::NEVER ? "never" : "standard");
    }
    append_optional_match(line, "yaml_revalidate", rule.action.revalidate);
    append_optional_match(line, "yaml_pin_in_cache", rule.action.pin_in_cache);
    append_optional_match(line, "yaml_ttl_in_cache", rule.action.ttl_in_cache);
    if (rule.action.ignore_no_cache.value_or(false) || rule.action.ignore_client_no_cache.value_or(false)) {
      append_matcher_pair(line, "yaml_ignore_client_no_cache", "true");
    }
    if (rule.action.ignore_no_cache.value_or(false) || rule.action.ignore_server_no_cache.value_or(false)) {
      append_matcher_pair(line, "yaml_ignore_server_no_cache", "true");
    }
    if (rule.action.cache_responses_to_cookies) {
      append_matcher_pair(line, TWEAK_CACHE_RESPONSES_TO_COOKIES, std::to_string(*rule.action.cache_responses_to_cookies));
    }

    matcher_config.append(line);
    matcher_config.push_back('\n');
  }

  return matcher_config;
}

std::unique_ptr<CC_table>
load_cache_control_table(ConfigContext ctx)
{
  constexpr int match_flags = ALLOW_HOST_TABLE | ALLOW_IP_TABLE | ALLOW_REGEX_TABLE | ALLOW_HOST_REGEX_TABLE | ALLOW_URL_TABLE;

  ats_scoped_str config_path(RecConfigReadConfigPath(CACHE_CONTROL_FILENAME_RECORD));
  auto           table =
    std::make_unique<CC_table>(CACHE_CONTROL_FILENAME_RECORD, modulePrefix, &http_dest_tags, match_flags | DONT_BUILD_TABLE, ctx);

  ink_release_assert(config_path);
  ink_strlcpy(table->config_file_path, config_path.get(), sizeof(table->config_file_path));
  table->flags = match_flags;

  // A legacy cache.config is refused at startup, so the configured file is
  // always read as cache.yaml whatever its name.
  config::CacheConfigParser parser;
  auto                      result = parser.parse(config_path.get());

  if (result.file_not_found) {
    CfgLoadLog(ctx, DL_Warning, "Cannot open cache configuration %s", config_path.get());
    return table;
  }
  if (!result.ok()) {
    CfgLoadFailWithErrata(ctx, result.errata, "%s failed to load", config_path.get());
    return nullptr;
  }

  // First-match ordering compares rule lines, so every rule for a URL or an
  // overlapping dest_ip range has to remain a candidate.
  table->flags |= KEEP_ALL_CANDIDATES;

  std::string matcher_config = build_matcher_config(result.value);
  table->m_numEntries        = table->BuildTableFromString(matcher_config.data(), ctx);

  return table;
}

} // end anonymous namespace

// Global Ptrs
CC_table *CacheControlTable = nullptr;

// struct CC_FreerContinuation
// Continuation to free old cache control lists after
//  a timeout
//
struct CC_FreerContinuation;
using CC_FreerContHandler = int (CC_FreerContinuation::*)(int, void *);
struct CC_FreerContinuation : public Continuation {
  CC_table *p;
  int
  freeEvent(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    Dbg(dbg_ctl_cache_control, "Deleting old table");
    delete p;
    delete this;
    return EVENT_DONE;
  }
  CC_FreerContinuation(CC_table *ap) : Continuation(nullptr), p(ap) { SET_HANDLER(&CC_FreerContinuation::freeEvent); }
};

//
//   Begin API functions
//
bool
host_rule_in_CacheControlTable()
{
  return (CacheControlTable->hostMatch ? true : false);
}

bool
ip_rule_in_CacheControlTable()
{
  return (CacheControlTable->ipMatch ? true : false);
}

void
initCacheControl()
{
  ink_assert(CacheControlTable == nullptr);
  reconfig_mutex = new_ProxyMutex();

  auto table = load_cache_control_table({});
  if (table) {
    CacheControlTable = table.release();
  } else {
    CacheControlTable = new CC_table(CACHE_CONTROL_FILENAME_RECORD, modulePrefix, &http_dest_tags,
                                     ALLOW_HOST_TABLE | ALLOW_IP_TABLE | ALLOW_REGEX_TABLE | ALLOW_HOST_REGEX_TABLE |
                                       ALLOW_URL_TABLE | DONT_BUILD_TABLE);
  }

  config::ConfigRegistry::Get_Instance().register_config( // File registration.
    "cache_control",                                      // registry key
    ts::filename::CACHE,                                  // default filename
    "proxy.config.cache.control.filename",                // record holding the filename
    [](ConfigContext ctx) { reloadCacheControl(ctx); },   // reload handler
    config::ConfigSource::FileOnly,                       // no RPC content source
    {"proxy.config.cache.control.filename"});             // trigger records
}

// void reloadCacheControl()
//
//  Called when the cache.conf file changes.  Since it called
//   infrequently, we do the load of new file as blocking I/O and
//   lock acquire is also blocking
//
void
reloadCacheControl(ConfigContext ctx)
{
  CfgLoadLog(ctx, DL_Note, "Cache configuration loading ...");
  Dbg(dbg_ctl_cache_control, "Cache configuration updated, reloading");

  auto new_table = load_cache_control_table(ctx);
  if (!new_table) {
    return;
  }

  CC_table *old_table = CacheControlTable;
  ink_atomic_swap(&CacheControlTable, new_table.release());
  eventProcessor.schedule_in(new CC_FreerContinuation(old_table), CACHE_CONTROL_TIMEOUT, ET_CALL);

  CfgLoadComplete(ctx, "Cache configuration finished loading");
}

void
getCacheControl(CacheControlResult *result, HttpRequestData *rdata, const OverridableHttpConfigParams *h_txn_conf, char *tag)
{
  rdata->tag = tag;
  CacheControlTable->Match(rdata, result);

  if (h_txn_conf->cache_ignore_client_no_cache) {
    result->ignore_client_no_cache = true;
  }

  if (h_txn_conf->cache_ignore_server_no_cache) {
    result->ignore_server_no_cache = true;
  }

  if (!h_txn_conf->cache_ignore_client_cc_max_age) {
    result->ignore_client_cc_max_age = false;
  }
}

//
//   End API functions
//

// void CacheControlResult::Print()
//
//  Debugging Method
//
void
CacheControlResult::Print() const
{
  printf("\t reval: %d, never-cache: %d, pin: %d, ignore-c: %d ignore-s: %d\n", revalidate_after, never_cache, pin_in_cache_for,
         ignore_client_no_cache, ignore_server_no_cache);
}

void
CacheControlRecord::Print() const
{
  switch (cache_action) {
  case CacheControlType::NEVER_CACHE:
    printf("\t\tcache: never\n");
    break;
  case CacheControlType::STANDARD_CACHE:
    printf("\t\tcache: standard\n");
    break;
  default:
    break;
  }
  if (revalidate_after != CC_UNSET_TIME) {
    printf("\t\trevalidate: %d\n", revalidate_after);
  }
  if (pin_in_cache_for != CC_UNSET_TIME) {
    printf("\t\tpin_in_cache: %d\n", pin_in_cache_for);
  }
  if (ttl_in_cache != CC_UNSET_TIME) {
    printf("\t\tttl_in_cache: %d\n", ttl_in_cache);
  }
  if (ignore_client_no_cache) {
    printf("\t\tignore_client_no_cache: true\n");
  }
  if (ignore_server_no_cache) {
    printf("\t\tignore_server_no_cache: true\n");
  }
  if (cache_responses_to_cookies >= 0) {
    printf("\t\t" TWEAK_CACHE_RESPONSES_TO_COOKIES ": %d\n", cache_responses_to_cookies);
  }
  ControlBase::Print();
}

Result
CacheControlRecord::Init(matcher_line *line_info)
{
  const char *tmp;
  const char *config_file_path = line_info->config_file_path ? line_info->config_file_path : ts::filename::CACHE;
  int         action_count     = 0;

  this->line_num = line_info->line_num;

  for (int i = 0; i < MATCHER_MAX_TOKENS && line_info->num_el; ++i) {
    char *label = line_info->line[0][i];
    char *val   = line_info->line[1][i];

    if (!label) {
      continue;
    }

    bool used = true;

    if (strcasecmp(label, TWEAK_CACHE_RESPONSES_TO_COOKIES) == 0) {
      char *ptr = nullptr;
      int   v   = strtol(val, &ptr, 0);

      if (ptr == val || *ptr != '\0' || v < 0 || v > 4) {
        return Result::failure("Value for " TWEAK_CACHE_RESPONSES_TO_COOKIES " must be an integer in the range 0..4");
      }
      cache_responses_to_cookies = v;
    } else if (strcasecmp(label, "yaml_cache") == 0) {
      if (strcasecmp(val, "never") == 0) {
        cache_action = CacheControlType::NEVER_CACHE;
      } else if (strcasecmp(val, "standard") == 0) {
        cache_action = CacheControlType::STANDARD_CACHE;
      } else {
        return Result::failure("%s Invalid cache action at line %d in %s", modulePrefix, line_num, config_file_path);
      }
    } else if (strcasecmp(label, "yaml_revalidate") == 0) {
      tmp = processDurationString(val, &revalidate_after);
      if (tmp != nullptr) {
        return Result::failure("%s %s at line %d in %s", modulePrefix, tmp, line_num, config_file_path);
      }
    } else if (strcasecmp(label, "yaml_pin_in_cache") == 0) {
      tmp = processDurationString(val, &pin_in_cache_for);
      if (tmp != nullptr) {
        return Result::failure("%s %s at line %d in %s", modulePrefix, tmp, line_num, config_file_path);
      }
    } else if (strcasecmp(label, "yaml_ttl_in_cache") == 0) {
      tmp = processDurationString(val, &ttl_in_cache);
      if (tmp != nullptr) {
        return Result::failure("%s %s at line %d in %s", modulePrefix, tmp, line_num, config_file_path);
      }
    } else if (strcasecmp(label, "yaml_ignore_client_no_cache") == 0) {
      if (strcasecmp(val, "true") != 0) {
        return Result::failure("%s Invalid boolean at line %d in %s", modulePrefix, line_num, config_file_path);
      }
      ignore_client_no_cache = true;
    } else if (strcasecmp(label, "yaml_ignore_server_no_cache") == 0) {
      if (strcasecmp(val, "true") != 0) {
        return Result::failure("%s Invalid boolean at line %d in %s", modulePrefix, line_num, config_file_path);
      }
      ignore_server_no_cache = true;
    } else {
      used = false;
    }

    if (used) {
      line_info->line[0][i] = nullptr;
      --line_info->num_el;
      ++action_count;
    }
  }

  if (action_count == 0) {
    return Result::failure("%s No action in %s at line %d", modulePrefix, config_file_path, line_num);
  }
  if (line_info->num_el > 0) {
    tmp = ProcessModifiers(line_info);
    if (tmp != nullptr) {
      return Result::failure("%s %s at line %d in %s", modulePrefix, tmp, line_num, config_file_path);
    }
  }
  return Result::ok();
}

// cache.yaml applies only the first matching rule, so a rule replaces the
// result only when it comes earlier than the rule that produced it.
void
CacheControlRecord::UpdateMatch(CacheControlResult *result, RequestData *rdata)
{
  HttpRequestData *h_rdata = static_cast<HttpRequestData *>(rdata);

  if (!this->CheckForMatch(h_rdata, result->matched_rule_line)) {
    return;
  }

  CacheControlResult rule_result;

  rule_result.matched_rule_line = this->line_num;
  if (cache_action == CacheControlType::NEVER_CACHE) {
    rule_result.never_cache = true;
    rule_result.never_line  = this->line_num;
  } else if (cache_action == CacheControlType::STANDARD_CACHE) {
    rule_result.never_cache = false;
    rule_result.never_line  = this->line_num;
  }
  if (revalidate_after != CC_UNSET_TIME) {
    rule_result.revalidate_after = revalidate_after;
    rule_result.reval_line       = this->line_num;
  }
  if (pin_in_cache_for != CC_UNSET_TIME) {
    rule_result.pin_in_cache_for = pin_in_cache_for;
    rule_result.pin_line         = this->line_num;
  }
  if (ttl_in_cache != CC_UNSET_TIME) {
    rule_result.ttl_in_cache = ttl_in_cache;
    rule_result.ttl_line     = this->line_num;
    rule_result.never_cache  = false;
    rule_result.never_line   = this->line_num;
  }
  rule_result.ignore_client_no_cache     = ignore_client_no_cache;
  rule_result.ignore_server_no_cache     = ignore_server_no_cache;
  rule_result.cache_responses_to_cookies = cache_responses_to_cookies;
  *result                                = rule_result;

  Dbg(dbg_ctl_cache_control, "Matched cache.yaml rule at line %d", this->line_num);
}
