/*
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

#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <stack>
#include <stdexcept>
#include <array>
#include <utility>
#include <getopt.h>

#include "ts/ts.h"
#include "ts/remap.h"
#include "ts/remap_version.h"

#include "proxy/http/remap/PluginFactory.h"
#include "records/RecCore.h"

#include "parser.h"
#include "ruleset.h"
#include "resources.h"
#include "conditions.h"
#include "conditions_geo.h"
#include "operators.h"

// Debugs
namespace header_rewrite_ns
{
std::once_flag initPlugin;
PluginFactory  plugin_factory;
} // namespace header_rewrite_ns

static void
initPluginFactory()
{
  header_rewrite_ns::plugin_factory.setRuntimeDir(RecConfigReadRuntimeDir()).addSearchDir(RecConfigReadPluginDir());
}

static void *
initGeoLibraries(const std::string &dbPath)
{
  if (dbPath.empty()) {
    return nullptr;
  }

  Dbg(pi_dbg_ctl, "Loading geo db %s", dbPath.c_str());

#if TS_USE_HRW_GEOIP
  return GeoIPConditionGeo::initLibrary(dbPath);
#elif TS_USE_HRW_MAXMINDDB
  return MMConditionGeo::initLibrary(dbPath);
#else
  return nullptr;
#endif
}

// Forward declaration for the main continuation.
static int cont_rewrite_headers(TSCont, TSEvent, void *);

// Simple wrapper around a configuration file / set. This is useful such that
// we can reuse most of the code for both global and per-remap rule sets.
class RulesConfig
{
public:
  RulesConfig(int timezone, int inboundIpSource, void *geo_handle = nullptr)
    : _timezone(timezone), _inboundIpSource(inboundIpSource), _geo_handle(geo_handle)
  {
    Dbg(dbg_ctl, "RulesConfig CTOR");
    _cont = TSContCreate(cont_rewrite_headers, nullptr);
    TSContDataSet(_cont, static_cast<void *>(this));
  }

  ~RulesConfig()
  {
    Dbg(dbg_ctl, "RulesConfig DTOR");
    TSContDestroy(_cont);
  }

  [[nodiscard]] TSCont
  continuation() const
  {
    return _cont;
  }

  [[nodiscard]] ResourceIDs
  resid(int hook) const
  {
    return _resids[hook];
  }

  [[nodiscard]] RuleSet *
  rule(int hook) const
  {
    return _rules[hook].get();
  }

  [[nodiscard]] int
  timezone() const
  {
    return _timezone;
  }

  [[nodiscard]] int
  inboundIpSource() const
  {
    return _inboundIpSource;
  }

  [[nodiscard]] void *
  geo_handle() const
  {
    return _geo_handle;
  }

  bool parse_config(const std::string &fname, TSHttpHookID default_hook, char *from_url = nullptr, char *to_url = nullptr);

private:
  void add_rule(std::unique_ptr<RuleSet> rule);

  TSCont                                                      _cont;
  std::array<std::unique_ptr<RuleSet>, TS_HTTP_LAST_HOOK + 1> _rules{};
  std::array<ResourceIDs, TS_HTTP_LAST_HOOK + 1>              _resids{};

  int _timezone        = 0;
  int _inboundIpSource = 0;

  void *_geo_handle = nullptr;
};

void
RulesConfig::add_rule(std::unique_ptr<RuleSet> rule)
{
  int hook = rule->get_hook();
  if (!_rules[hook]) {
    _rules[hook] = std::move(rule);
  } else {
    _rules[hook]->append(std::move(rule));
  }
}

// Helper function to validate a single CondOpSection before transitioning or finishing
static bool
validate_section_completion(Parser::CondClause clause, bool has_condition, bool has_operator, const std::string &fname, int lineno)
{
  switch (clause) {
  case Parser::CondClause::ELIF:
    if (!has_condition || !has_operator) {
      TSError("[%s] ELIF conditions without operators are not allowed in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
      return false;
    }
    break;

  case Parser::CondClause::ELSE:
    if (has_condition) {
      TSError("[%s] conditions not allowed in ELSE clause in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
      return false;
    }
    if (!has_operator) {
      TSError("[%s] ELSE clause without operators is not allowed in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
      return false;
    }
    break;

  case Parser::CondClause::COND:
  case Parser::CondClause::OPER:
  case Parser::CondClause::IF:
    if (!has_operator) {
      TSError("[%s] conditions without operators are not allowed in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
      return false;
    }
    break;

  case Parser::CondClause::ENDIF:
    break;
  }

  return true;
}

static bool
validate_section_transition(Parser::CondClause clause, bool has_condition, bool has_operator, bool next_is_else,
                            const std::string &fname, int lineno)
{
  if (!validate_section_completion(clause, has_condition, has_operator, fname, lineno)) {
    return false;
  }
  if (clause == Parser::CondClause::ELSE) {
    TSError("[%s] %s clause not allowed after ELSE in file: %s, lineno: %d", PLUGIN_NAME, next_is_else ? "ELSE" : "ELIF",
            fname.c_str(), lineno);
    return false;
  }
  return true;
}

static bool
validate_rule_completion(RuleSet *rule, const std::string &fname, int lineno)
{
  TSAssert(rule);

  if (!validate_section_completion(rule->get_clause(), rule->section_has_condition(), rule->section_has_operator(), fname,
                                   lineno)) {
    return false;
  }
  if (!rule->has_operator()) {
    TSError("[%s] conditions without operators are not allowed in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
    return false;
  }
  return true;
}

///////////////////////////////////////////////////////////////////////////////
// Config parser, use to parse both the global, and per-remap, configurations.
//
// Note that this isn't particularly efficient, but it's a startup time cost
// anyways (or reload for remap.config), so not really in the critical path.
//
bool
RulesConfig::parse_config(const std::string &fname, TSHttpHookID default_hook, char *from_url, char *to_url)
{
  struct PendingGroup {
    ConditionGroup                 *parent = nullptr;
    std::unique_ptr<ConditionGroup> group;
  };

  std::unique_ptr<RuleSet>                rule(nullptr);
  std::string                             filename;
  int                                     lineno = 0;
  ConditionGroup                         *group  = nullptr;
  std::stack<PendingGroup>                group_stack;
  std::stack<std::unique_ptr<OperatorIf>> if_stack;

  constexpr int MAX_IF_NESTING_DEPTH = 10;

  if (0 == fname.size()) {
    TSError("[%s] no config filename provided", PLUGIN_NAME);
    return false;
  }

  if (fname[0] != '/') {
    filename  = TSConfigDirGet();
    filename += "/" + fname;
  } else {
    filename = fname;
  }

  auto reader = openConfig(filename);
  if (!reader || !reader->stream) {
    TSError("[%s] unable to open %s", PLUGIN_NAME, filename.c_str());
    return false;
  }

  Dbg(dbg_ctl, "Parsing started on file: %s", filename.c_str());

  while (!reader->stream->eof()) {
    std::string line;

    getline(*reader->stream, line);
    ++lineno;
    Dbg(dbg_ctl, "Reading line: %d: %s", lineno, line.c_str());

    while (std::isspace(line[0])) {
      line.erase(0, 1);
    }

    while (line.length() > 0 && std::isspace(line[line.length() - 1])) {
      line.erase(line.length() - 1, 1);
    }

    if (line.empty() || (line[0] == '#')) {
      continue;
    }

    Parser p(from_url, to_url);

    // Tokenize and parse this line
    if (!p.parse_line(line)) {
      TSError("[%s] Error parsing file '%s', line '%s', lineno: %d", PLUGIN_NAME, filename.c_str(), line.c_str(), lineno);
      Dbg(dbg_ctl, "Error parsing line '%s', lineno: %d", line.c_str(), lineno);
      return false;
    }

    if (p.empty()) {
      continue;
    }

    TSHttpHookID hook    = default_hook;
    bool         is_hook = p.cond_is_hook(hook);

    // Deal with the elif / else special keywords, these are neither conditions nor operators.
    if (p.is_else() || p.is_elif()) {
      Dbg(pi_dbg_ctl, "Entering elif/else, CondClause=%d", static_cast<int>(p.get_clause()));
      if (!group_stack.empty()) {
        TSError("[%s] mismatched %%{GROUP} conditions in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
        return false;
      }

      if (!if_stack.empty()) {
        if (!validate_section_transition(if_stack.top()->get_clause(), if_stack.top()->section_has_condition(),
                                         if_stack.top()->section_has_operator(), p.is_else(), fname, lineno)) {
          return false;
        }
        group = if_stack.top()->new_section(p.get_clause());
        continue;
      } else if (rule) {
        if (!validate_section_transition(rule->get_clause(), rule->section_has_condition(), rule->section_has_operator(),
                                         p.is_else(), fname, lineno)) {
          return false;
        }
        group = rule->new_section(p.get_clause());
        continue;
      } else {
        TSError("[%s] ELSE/ELIF clause without preceding conditions in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
        return false;
      }
    }

    // If we are at the beginning of a new condition, save away the previous rule (but only if it has operators).
    if (p.is_cond() && rule && if_stack.empty() && (is_hook || rule->section_has_operator())) {
      if (!validate_rule_completion(rule.get(), fname, lineno)) {
        return false;
      } else {
        add_rule(std::exchange(rule, nullptr));
      }
    }

    if (!rule) {
      if (!group_stack.empty()) {
        TSError("[%s] mismatched %%{GROUP} conditions in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
        return false;
      }

      rule = std::make_unique<RuleSet>();
      rule->set_hook(hook);
      group = rule->get_group(); // This the implicit rule group to begin with
      Dbg(pi_dbg_ctl, "New RuleSet in %%{%s} at %s:%d",
          (hook == TS_REMAP_PSEUDO_HOOK) ? "REMAP_PSEUDO_HOOK" : TSHttpHookNameLookup(hook), fname.c_str(), lineno);

      if (is_hook) {
        // Check if the hooks are not available for the remap mode
        if ((default_hook == TS_REMAP_PSEUDO_HOOK) &&
            ((TS_HTTP_READ_REQUEST_HDR_HOOK == hook) || (TS_HTTP_PRE_REMAP_HOOK == hook))) {
          TSError("[%s] you can not use cond %%{%s} in a remap rule, lineno: %d", PLUGIN_NAME, p.get_op().c_str(), lineno);
          return false;
        }
        if (!p.get_arg().empty()) {
          TSError("[%s] hook condition %%{%s} takes no arguments (got '%s') in file: %s, lineno: %d", PLUGIN_NAME,
                  p.get_op().c_str(), p.get_arg().c_str(), fname.c_str(), lineno);
          return false;
        }
        p.consume_mod("AND");
        if (!p.validate_mods()) {
          return false;
        }
        continue;
      }
    } else {
      if (is_hook) {
        TSError("[%s] cond %%{%s} at %s:%d should be the first hook condition in the rule set and each rule set should contain "
                "only one hook condition",
                PLUGIN_NAME, p.get_op().c_str(), fname.c_str(), lineno);
        return false;
      }
    }

    // This is pretty ugly, but it turns out, some conditions / operators can fail (regexes), which didn't use to be the case.
    // Long term, maybe we need to percolate all this up through add_condition() / add_operator() rather than this big ugly try.
    try {
      if (p.is_cond()) {
        std::unique_ptr<Condition> cond;

        if (!if_stack.empty()) {
          cond.reset(if_stack.top()->make_condition(p, filename.c_str(), lineno));
        } else {
          cond.reset(rule->make_condition(p, filename.c_str(), lineno));
        }

        if (!cond) {
          throw std::runtime_error("add_condition() failed");
        }
        if (auto *ngrp = dynamic_cast<ConditionGroup *>(cond.get())) {
          if (ngrp->closes()) {
            // Closing a group, pop the stack
            if (group_stack.empty()) {
              throw std::runtime_error("unmatched %{GROUP}");
            }
            auto pending = std::move(group_stack.top());
            group_stack.pop();
            pending.group->set_mods(cond->mods());
            group = pending.parent;
            group->add_condition(pending.group.release()); // Add the previous group to the current group's conditions
          } else {
            // New group; keep ownership in group_stack until %{GROUP:END}
            std::unique_ptr<ConditionGroup> pending(ngrp);
            cond.release();
            ConditionGroup *parent = group;
            group                  = pending.get();
            group_stack.push(PendingGroup{parent, std::move(pending)});
          }
        } else {
          group->add_condition(cond.release());
        }
      } else {
        if (p.is_if()) {
          if (!group_stack.empty()) {
            TSError("[%s] mismatched %%{GROUP} conditions in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
            return false;
          }
          if (if_stack.size() >= MAX_IF_NESTING_DEPTH) {
            throw std::runtime_error("maximum if nesting depth exceeded");
          }

          if_stack.push(std::make_unique<OperatorIf>());
          group = if_stack.top()->get_group(); // Set group to the new OperatorIf's group
          Dbg(dbg_ctl, "Started nested OperatorIf, depth: %zu", if_stack.size());

        } else if (p.is_endif()) {
          if (!group_stack.empty()) {
            TSError("[%s] mismatched %%{GROUP} conditions in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
            return false;
          }
          if (if_stack.empty()) {
            throw std::runtime_error("endif without matching if");
          }
          if (!validate_section_completion(if_stack.top()->get_clause(), if_stack.top()->section_has_condition(),
                                           if_stack.top()->section_has_operator(), fname, lineno)) {
            return false;
          }

          auto op_if = std::move(if_stack.top());

          if_stack.pop();
          if (!if_stack.empty()) {
            auto *parent_sec = if_stack.top()->cur_section();

            if (parent_sec->ops.oper) {
              parent_sec->ops.oper->append(op_if.release());
            } else {
              parent_sec->ops.oper = std::move(op_if);
            }
            group = if_stack.top()->get_group();
          } else {
            if (!rule->add_operator(std::move(op_if))) {
              throw std::runtime_error("Failed to add nested OperatorIf to RuleSet");
            }
            group = rule->get_group();
          }
          Dbg(dbg_ctl, "Completed nested OperatorIf, depth now: %zu", if_stack.size());

        } else {
          if (!if_stack.empty()) {
            if (!if_stack.top()->add_operator(p, filename.c_str(), lineno)) {
              throw std::runtime_error("add_operator() failed in nested OperatorIf");
            }
          } else {
            if (!rule->add_operator(p, filename.c_str(), lineno)) {
              throw std::runtime_error("add_operator() failed");
            }
          }
        }
      }
    } catch (std::runtime_error &e) {
      TSError("[%s] header_rewrite configuration exception: %s in file: %s, lineno: %d", PLUGIN_NAME, e.what(), fname.c_str(),
              lineno);
      return false;
    }
  }

  if (reader->pipebuf) {
    reader->pipebuf->close();
    if (reader->pipebuf->exit_status() != 0) {
      TSError("[%s] hrw4u preprocessor exited with non-zero status (%d): %s", PLUGIN_NAME, reader->pipebuf->exit_status(),
              fname.c_str());
      return false;
    }
  }

  if (!group_stack.empty()) {
    TSError("[%s] missing final %%{GROUP:END} condition in file: %s, lineno: %d", PLUGIN_NAME, fname.c_str(), lineno);
    return false;
  }

  // Check for unmatched if statements
  if (!if_stack.empty()) {
    TSError("[%s] %zu unmatched 'if' statement(s) without 'endif' in file: %s", PLUGIN_NAME, if_stack.size(), fname.c_str());
    return false;
  }

  // Add the last rule (possibly the only rule)
  if (rule) {
    if (!validate_rule_completion(rule.get(), fname, lineno)) {
      return false;
    } else {
      add_rule(std::move(rule));
    }
  }

  // Collect all resource IDs that we need
  for (size_t i = TS_HTTP_READ_REQUEST_HDR_HOOK; i <= TS_HTTP_LAST_HOOK; ++i) {
    if (_rules[i]) {
      _resids[i] = _rules[i]->get_all_resource_ids();
    }
  }

  return true;
}

static void
setPluginControlValues(TSHttpTxn txnp, RulesConfig *conf)
{
  if (conf->timezone() != 0 || conf->inboundIpSource() != 0) {
    int             slot = Statement::acquire_txn_private_slot();
    PrivateSlotData private_data;

    private_data.raw       = reinterpret_cast<uint64_t>(TSUserArgGet(txnp, slot));
    private_data.timezone  = conf->timezone();
    private_data.ip_source = conf->inboundIpSource();
    TSUserArgSet(txnp, slot, reinterpret_cast<void *>(private_data.raw));
  }
}

///////////////////////////////////////////////////////////////////////////////
// Continuation
//
static int
cont_rewrite_headers(TSCont contp, TSEvent event, void *edata)
{
  auto         txnp = static_cast<TSHttpTxn>(edata);
  TSHttpHookID hook = TS_HTTP_LAST_HOOK;
  auto        *conf = static_cast<RulesConfig *>(TSContDataGet(contp));

  switch (event) {
  case TS_EVENT_HTTP_READ_RESPONSE_HDR:
    hook = TS_HTTP_READ_RESPONSE_HDR_HOOK;
    break;
  case TS_EVENT_HTTP_READ_REQUEST_HDR:
    hook = TS_HTTP_READ_REQUEST_HDR_HOOK;
    break;
  case TS_EVENT_HTTP_READ_REQUEST_PRE_REMAP:
    hook = TS_HTTP_PRE_REMAP_HOOK;
    break;
  case TS_EVENT_HTTP_POST_REMAP:
    hook = TS_HTTP_POST_REMAP_HOOK;
    break;
  case TS_EVENT_HTTP_SEND_REQUEST_HDR:
    hook = TS_HTTP_SEND_REQUEST_HDR_HOOK;
    break;
  case TS_EVENT_HTTP_SEND_RESPONSE_HDR:
    hook = TS_HTTP_SEND_RESPONSE_HDR_HOOK;
    break;
  case TS_EVENT_HTTP_TXN_START:
    hook = TS_HTTP_TXN_START_HOOK;
    setPluginControlValues(txnp, conf);
    break;
  case TS_EVENT_HTTP_TXN_CLOSE:
    hook = TS_HTTP_TXN_CLOSE_HOOK;
    break;
  default:
    TSError("[%s] unknown event for this plugin", PLUGIN_NAME);
    Dbg(pi_dbg_ctl, "unknown event for this plugin");
    break;
  }

  bool reenable{true};

  if (hook != TS_HTTP_LAST_HOOK) {
    RuleSet  *rule = conf->rule(hook);
    Resources res(txnp, contp);

    res.geo_handle = conf->geo_handle();

    // Get the resources necessary to process this event
    res.gather(conf->resid(hook), hook);

    while (rule) {
      const OperModifiers rt = rule->exec(res);

      if (rt & OPER_NO_REENABLE) {
        reenable = false;
      }

      if (rule->last() || (rt & OPER_LAST)) {
        break; // Conditional break, force a break with [L]
      }
      rule = rule->next.get();
    }
  }

  if (reenable) {
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
  }

  return 0;
}

static const struct option longopt[] = {
  {.name = "geo-db-path",       .has_arg = required_argument, .flag = nullptr, .val = 'm' },
  {.name = "timezone",          .has_arg = required_argument, .flag = nullptr, .val = 't' },
  {.name = "inbound-ip-source", .has_arg = required_argument, .flag = nullptr, .val = 'i' },
  {.name = nullptr,             .has_arg = no_argument,       .flag = nullptr, .val = '\0'}
};

static bool
parse_plugin_options(int argc, char *const argv[], std::string &geoDBpath, int &timezone, int &inboundIpSource)
{
  while (true) {
    int opt = getopt_long(argc, argv, "m:t:i:", longopt, nullptr);

    if (opt == -1) {
      return true;
    }

    switch (opt) {
    case 'm':
      geoDBpath = optarg;
      break;
    case 't':
      Dbg(pi_dbg_ctl, "Default timezone %s", optarg);
      if (strcmp(optarg, "LOCAL") == 0) {
        timezone = TIMEZONE_LOCAL;
      } else if (strcmp(optarg, "GMT") == 0) {
        timezone = TIMEZONE_GMT;
      } else {
        TSError("[%s] Unknown value for timezone parameter: %s", PLUGIN_NAME, optarg);
        return false;
      }
      break;
    case 'i':
      Dbg(pi_dbg_ctl, "Default inbound IP source %s", optarg);
      if (strcmp(optarg, "PEER") == 0) {
        inboundIpSource = IP_SRC_PEER;
      } else if (strcmp(optarg, "PROXY") == 0) {
        inboundIpSource = IP_SRC_PROXY;
      } else if (strcmp(optarg, "PLUGIN") == 0) {
        inboundIpSource = IP_SRC_PLUGIN;
      } else {
        TSError("[%s] Unknown value for inbound-ip-source parameter: %s", PLUGIN_NAME, optarg);
        return false;
      }
      break;
    default:
      if (optind > 0 && optind <= argc) {
        TSError("[%s] Unknown or invalid plugin option '%s'", PLUGIN_NAME, argv[optind - 1]);
      } else {
        TSError("[%s] Unknown or invalid plugin option '-%c'", PLUGIN_NAME, optopt ? optopt : '?');
      }
      return false;
    }
  }
}

///////////////////////////////////////////////////////////////////////////////
// Initialize the InkAPI plugin for the global hooks we support.
//
void
TSPluginInit(int argc, const char *argv[])
{
  TSPluginRegistrationInfo info;

  info.plugin_name   = (char *)PLUGIN_NAME;
  info.vendor_name   = (char *)"Apache Software Foundation";
  info.support_email = (char *)"dev@trafficserver.apache.org";

  if (TS_SUCCESS != TSPluginRegister(&info)) {
    TSError("[%s] plugin registration failed", PLUGIN_NAME);
    return;
  }

  init_hrw_work_stats();

  std::string geoDBpath;
  int         inboundIpSource = 0;
  int         timezone        = 0;
  if (!parse_plugin_options(argc, const_cast<char *const *>(argv), geoDBpath, timezone, inboundIpSource)) {
    TSFatal("[%s] invalid plugin options", PLUGIN_NAME);
  }

  if (!geoDBpath.empty() && !geoDBpath.starts_with('/')) {
    geoDBpath = std::string(TSConfigDirGet()) + '/' + geoDBpath;
  }

  Dbg(pi_dbg_ctl, "Global geo db %s", geoDBpath.c_str());

  void *geo_handle = initGeoLibraries(geoDBpath);
  std::call_once(initPlugin, initPluginFactory);

  // Parse the global config file(s). All rules are just appended
  // to the "global" Rules configuration.
  auto *conf       = new RulesConfig(timezone, inboundIpSource, geo_handle);
  bool  got_config = false;

  for (int i = optind; i < argc; ++i) {
    // Parse the config file(s). Note that multiple config files are
    // just appended to the configurations.
    Dbg(pi_dbg_ctl, "Loading global configuration file %s", argv[i]);
    if (conf->parse_config(argv[i], TS_HTTP_READ_RESPONSE_HDR_HOOK)) {
      Dbg(pi_dbg_ctl, "Successfully loaded global config file %s", argv[i]);
      got_config = true;
    } else {
      delete conf;
      TSFatal("[%s] failed to parse configuration file %s", PLUGIN_NAME, argv[i]);
    }
  }

  if (!got_config) {
    delete conf;
    TSFatal("[%s] failed to parse any configuration file", PLUGIN_NAME);
  }

  TSCont contp = TSContCreate(cont_rewrite_headers, nullptr);
  TSContDataSet(contp, conf);

  // We always need to hook TXN_START to call setPluginControlValues at the beginning.
  TSHttpHookAdd(TS_HTTP_TXN_START_HOOK, contp);

  for (int i = TS_HTTP_READ_REQUEST_HDR_HOOK; i < TS_HTTP_LAST_HOOK; ++i) {
    if (conf->rule(i)) {
      Dbg(pi_dbg_ctl, "Adding global ruleset to hook=%s", TSHttpHookNameLookup(static_cast<TSHttpHookID>(i)));
      TSHttpHookAdd(static_cast<TSHttpHookID>(i), contp);
    }
  }
}

///////////////////////////////////////////////////////////////////////////////
// Initialize the plugin as a remap plugin.
//
TSReturnCode
TSRemapInit(TSRemapInterface *api_info, char *errbuf, int errbuf_size)
{
  CHECK_REMAP_API_COMPATIBILITY(api_info, errbuf, errbuf_size);
  Dbg(pi_dbg_ctl, "Remap plugin is successfully initialized");

  init_hrw_work_stats();

  return TS_SUCCESS;
}

TSReturnCode
TSRemapNewInstance(int argc, char *argv[], void **ih, char * /* errbuf ATS_UNUSED */, int /* errbuf_size ATS_UNUSED */)
{
  Dbg(pi_dbg_ctl, "Instantiating a new remap.config plugin rule");

  if (argc < 3) {
    TSError("[%s] Unable to create remap instance, need config file", PLUGIN_NAME);
    return TS_ERROR;
  }

  char *from_url = argv[0];
  char *to_url   = argv[1];

  // argv contains the "to" and "from" URLs. Skip the first so that the
  // second one poses as the program name.
  --argc;
  ++argv;

  std::string geoDBpath;
  int         timezone        = 0;
  int         inboundIpSource = 0;
  if (!parse_plugin_options(argc, (char *const *)argv, geoDBpath, timezone, inboundIpSource)) {
    TSError("[%s] Unable to create remap instance, invalid plugin options", PLUGIN_NAME);
    return TS_ERROR;
  }

  if (optind >= argc) {
    TSError("[%s] Unable to create remap instance, need config file", PLUGIN_NAME);
    return TS_ERROR;
  }

  void *geo_handle = nullptr;

  if (!geoDBpath.empty()) {
    if (!geoDBpath.starts_with('/')) {
      geoDBpath = std::string(TSConfigDirGet()) + '/' + geoDBpath;
    }
    Dbg(pi_dbg_ctl, "Remap geo db %s", geoDBpath.c_str());
    geo_handle = initGeoLibraries(geoDBpath);
  }

  std::call_once(initPlugin, initPluginFactory);

  auto *conf = new RulesConfig(timezone, inboundIpSource, geo_handle);

  for (int i = optind; i < argc; ++i) {
    Dbg(pi_dbg_ctl, "Loading remap configuration file %s", argv[i]);
    if (!conf->parse_config(argv[i], TS_REMAP_PSEUDO_HOOK, from_url, to_url)) {
      TSError("[%s] Unable to create remap instance", PLUGIN_NAME);
      delete conf;
      return TS_ERROR;
    } else {
      Dbg(pi_dbg_ctl, "Successfully loaded remap config file %s", argv[i]);
    }
  }

  *ih = static_cast<void *>(conf);

  return TS_SUCCESS;
}

void
TSRemapDeleteInstance(void *ih)
{
  Dbg(pi_dbg_ctl, "Deleting RulesConfig");
  delete static_cast<RulesConfig *>(ih);
}

///////////////////////////////////////////////////////////////////////////////
// This is the main "entry" point for the plugin, called for every request.
//
TSRemapStatus
TSRemapDoRemap(void *ih, TSHttpTxn rh, TSRemapRequestInfo *rri)
{
  // Make sure things are properly setup (this should never happen)
  if (nullptr == ih) {
    Dbg(pi_dbg_ctl, "No Rules configured, falling back to default");
    return TSREMAP_NO_REMAP;
  }

  TSRemapStatus rval = TSREMAP_NO_REMAP;
  auto         *conf = static_cast<RulesConfig *>(ih);

  setPluginControlValues(rh, conf);

  // Go through all hooks we support, and setup the txn hook(s) as necessary
  for (int i = TS_HTTP_READ_REQUEST_HDR_HOOK; i < TS_HTTP_LAST_HOOK; ++i) {
    if (conf->rule(i)) {
      TSHttpTxnHookAdd(rh, static_cast<TSHttpHookID>(i), conf->continuation());
      Dbg(pi_dbg_ctl, "Added remapped TXN hook=%s", TSHttpHookNameLookup(static_cast<TSHttpHookID>(i)));
    }
  }

  // Now handle the remap specific rules for the "remap hook" (which is not a real hook).
  // This is sufficiently different than the normal cont_rewrite_headers() callback, and
  // we can't (shouldn't) schedule this as a TXN hook.
  RuleSet  *rule = conf->rule(TS_REMAP_PSEUDO_HOOK);
  Resources res(rh, rri);

  res.geo_handle = conf->geo_handle();

  if (rule) {
    res.gather(conf->resid(TS_REMAP_PSEUDO_HOOK), TS_REMAP_PSEUDO_HOOK);

    do {
      const OperModifiers rt = rule->exec(res);

      ink_assert((rt & OPER_NO_REENABLE) == 0);

      if (res.changed_url == true) {
        rval = TSREMAP_DID_REMAP;
      }

      if (rule->last() || (rt & OPER_LAST)) {
        break; // Conditional break, force a break with [L]
      }

    } while ((rule = rule->next.get()));
  }

  Dbg(dbg_ctl, "Returning from TSRemapDoRemap with status: %d", rval);
  return rval;
}
