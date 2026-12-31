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

#include "P_CacheHosting.h"
#include "Stripe.h"
#include "iocore/cache/CacheDefs.h"
#include "mgmt/config/ConfigContextDiags.h"
#include "swoc/swoc_file.h"

#include "config/hosting.h"
#include "records/LegacyConfigFiles.h"
#include "swoc/TextView.h"
#include "tscore/HostLookup.h"
#include "tscore/Filenames.h"
#include "tsutil/DbgCtl.h"

#include <unordered_map>

namespace
{

DbgCtl dbg_ctl_cache_hosting{"cache_hosting"};
DbgCtl dbg_ctl_matcher{"matcher"};

} // end anonymous namespace

/*************************************************************
 *   Begin class HostMatcher
 *************************************************************/

CacheHostMatcher::CacheHostMatcher(const char *name, CacheType typ) : data_array(nullptr), array_len(-1), num_el(-1), type(typ)
{
  host_lookup = std::make_unique<HostLookup>(name);
}

CacheHostMatcher::~CacheHostMatcher()
{
  delete[] data_array;
}

//
// template <class Data,class Result>
// void HostMatcher<Data,Result>::Print()
//
//  Debugging Method
//
void
CacheHostMatcher::Print() const
{
  printf("\tHost/Domain Matcher with %d elements\n", num_el);
  host_lookup->Print(PrintFunc);
}

//
// template <class Data,class Result>
// void CacheHostMatcher::PrintFunc(void* opaque_data)
//
//  Debugging Method
//
void
CacheHostMatcher::PrintFunc(void *opaque_data)
{
  CacheHostRecord *d = static_cast<CacheHostRecord *>(opaque_data);
  d->Print();
}

// void CacheHostMatcher::AllocateSpace(int num_entries)
//
//  Allocates the HostLeaf and Data arrays
//
void
CacheHostMatcher::AllocateSpace(int num_entries)
{
  // Should not have been allocated before
  ink_assert(array_len == -1);

  host_lookup->AllocateSpace(num_entries);

  data_array = new CacheHostRecord[num_entries];

  array_len = num_entries;
  num_el    = 0;
}

// void CacheHostMatcher::Match(std::string_view rdata, Result* result)
//
//  Searches our tree and updates argresult for each element matching
//    arg hostname
//
void
CacheHostMatcher::Match(std::string_view rdata, CacheHostResult *result) const
{
  void            *opaque_ptr;
  CacheHostRecord *data_ptr;
  bool             r;

  // Check to see if there is any work to do before making
  //   the string copy
  if (num_el <= 0) {
    return;
  }

  if (rdata.empty()) {
    return;
  }

  HostLookupState s;

  r = host_lookup->MatchFirst(rdata, &s, &opaque_ptr);

  while (r == true) {
    ink_assert(opaque_ptr != nullptr);
    data_ptr = static_cast<CacheHostRecord *>(opaque_ptr);
    data_ptr->UpdateMatch(result);

    r = host_lookup->MatchNext(&s, &opaque_ptr);
  }
}

bool
CacheHostMatcher::NewEntry(config::HostingRule const &rule, std::string &error)
{
  // Make sure space has been allocated and that we do not overrun the array.
  ink_assert(num_el >= 0);
  ink_assert(num_el < array_len);

  CacheHostRecord *cur_d = data_array + num_el;

  if (cur_d->Init(rule.volumes, type, error) != 0) {
    return false;
  }
  Dbg(dbg_ctl_cache_hosting, "%s: %s, host record: %p", rule.match == config::HostingMatchType::DOMAIN_NAME ? "domain" : "hostname",
      rule.name.c_str(), cur_d);
  host_lookup->NewEntry(rule.name, rule.match == config::HostingMatchType::DOMAIN_NAME, cur_d);

  num_el++;
  return true;
}

/*************************************************************
 *   End class HostMatcher
 *************************************************************/

CacheHostTable::CacheHostTable(Cache *c, CacheType typ, ConfigContext ctx)
{
  type         = typ;
  cache        = c;
  matcher_name = "[CacheHosting]";

  std::string const config_path = resolve_legacy_config_path(ts::filename::HOSTING);

  m_numEntries = this->BuildTable(config_path.c_str(), ctx);
}

CacheHostTable::~CacheHostTable() {}

// void ControlMatcher<Data, Result>::Print()
//
//   Debugging method
//
void
CacheHostTable::Print() const
{
  printf("Control Matcher Table: %s\n", matcher_name);
  if (hostMatch != nullptr) {
    hostMatch->Print();
  }
}

// void ControlMatcher<Result>::Match(std::string_view rdata
//                                    Result* result)
//
//   Queries each table for the Result*
//
void
CacheHostTable::Match(std::string_view rdata, CacheHostResult *result) const
{
  hostMatch->Match(rdata, result);
}

void
CacheHostTable::fail_load(ConfigContext ctx, const char *config_file_path, std::string_view reason)
{
  m_load_failed = true;
  hostMatch.reset();
  CfgLoadFail(ctx, "%s failed to load: %.*s", config_file_path, static_cast<int>(reason.size()), reason.data());
}

int
CacheHostTable::BuildTable(const char *config_file_path, ConfigContext ctx)
{
  CfgLoadLog(ctx, DL_Note, "%s loading ...", config_file_path);

  // Startup refuses an ambiguous pair of hosting files, but either one can appear after
  // startup. Keep the active volume assignments rather than switch to the YAML file.
  if (std::string const conflict = legacy_config_conflict(ts::filename::HOSTING); !conflict.empty()) {
    fail_load(ctx, config_file_path, conflict);
    return 0;
  }

  std::error_code ec;
  std::string     content{swoc::file::load(swoc::file::path{config_file_path}, ec)};

  if (ec) {
    if (ec.value() != ENOENT) {
      fail_load(ctx, config_file_path, strerror(ec.value()));
      return 0;
    }
    // Without a hosting file every volume serves every origin, as with an empty one.
    CfgLoadLog(ctx, DL_Warning, "Cannot open the config file: %s - %s", config_file_path, strerror(ec.value()));
    content.clear();
  }

  // A lone hosting.config, or a .config file named by the filename record, is still
  // read in the legacy line format; check_legacy_config_files() warned about it.
  bool const            is_legacy = swoc::TextView{config_file_path}.ends_with(".config");
  config::HostingParser parser;
  auto const            parsed = is_legacy ? parser.parse_legacy_content(content) : parser.parse_content(content);

  if (!parsed.ok()) {
    std::string reason;

    for (auto const &annotation : parsed.errata) {
      if (!reason.empty()) {
        reason += "; ";
      }
      reason += annotation.text();
    }
    fail_load(ctx, config_file_path, reason);
    return 0;
  }

  config::HostingConfig const &config = parsed.value;

  if (!config.has_default && config.rules.empty()) {
    // No hosting customers: every volume of this cache type is generic.
    if (gen_host_rec.Init(type)) {
      CfgLoadLog(ctx, DL_Warning, "Problems encountered while initializing the Generic Volume");
    }
    CfgLoadLog(ctx, DL_Note, "%s finished loading", ts::filename::HOSTING);
    return 0;
  }

  std::string error;

  if (!config.rules.empty()) {
    hostMatch = std::make_unique<CacheHostMatcher>(matcher_name, type);
    hostMatch->AllocateSpace(static_cast<int>(config.rules.size()));
    for (auto const &rule : config.rules) {
      if (!hostMatch->NewEntry(rule, error)) {
        fail_load(ctx, config_file_path, "rule for '" + rule.name + "' at line " + std::to_string(rule.line) + ": " + error);
        return 0;
      }
    }
  }

  if (config.has_default) {
    if (gen_host_rec.Init(config.default_volumes, type, error) != 0) {
      fail_load(ctx, config_file_path, "default volumes: " + error);
      return 0;
    }
  } else {
    const char *cache_type = (type == CacheType::HTTP) ? "http" : "mixt";
    CfgLoadLog(ctx, DL_Warning, "No Volumes specified for Generic Hostnames for %s documents: %s cache will be disabled",
               cache_type, cache_type);
  }

  CfgLoadLog(ctx, DL_Note, "%s finished loading", ts::filename::HOSTING);

  if (dbg_ctl_matcher.on()) {
    Print();
  }
  return static_cast<int>(config.rules.size());
}

int
CacheHostRecord::Init(CacheType typ)
{
  int                    i, j;
  extern Queue<CacheVol> cp_list;
  extern int             cp_list_len;

  num_vols = 0;
  type     = typ;
  cp       = static_cast<CacheVol **>(ats_malloc(cp_list_len * sizeof(CacheVol *)));
  memset(cp, 0, cp_list_len * sizeof(CacheVol *));
  num_cachevols    = 0;
  CacheVol *cachep = cp_list.head;
  for (; cachep; cachep = cachep->link.next) {
    if (cachep->scheme == type) {
      Dbg(dbg_ctl_cache_hosting, "Host Record: %p, Volume: %d, size: %" PRId64, this, cachep->vol_number, (int64_t)cachep->size);
      cp[num_cachevols] = cachep;
      num_cachevols++;
      num_vols += cachep->num_vols;
    }
  }
  if (!num_cachevols) {
    Warning("error: No volumes found for Cache Type %d", static_cast<int>(type));
    return -1;
  }
  stripes     = static_cast<StripeSM **>(ats_malloc(num_vols * sizeof(StripeSM *)));
  int counter = 0;
  for (i = 0; i < num_cachevols; i++) {
    CacheVol *cachep1 = cp[i];
    for (j = 0; j < cachep1->num_vols; j++) {
      stripes[counter++] = cachep1->stripes[j];
    }
  }
  ink_assert(counter == num_vols);

  build_vol_hash_table(this);
  return 0;
}

int
CacheHostRecord::Init(std::vector<int> const &volumes, CacheType typ, std::string &error)
{
  extern Queue<CacheVol> cp_list;

  std::vector<CacheVol *> selected;
  int                     total_stripes = 0;

  for (int const volume_number : volumes) {
    CacheVol *match   = nullptr;
    bool      present = false;

    for (CacheVol *cachep = cp_list.head; cachep; cachep = cachep->link.next) {
      if (cachep->vol_number == volume_number) {
        present = true;
        if (cachep->scheme == typ) {
          match = cachep;
          break;
        }
      }
    }
    if (!present) {
      error = "volume " + std::to_string(volume_number) + " is not configured in " + ts::filename::STORAGE;
      return -1;
    }
    if (match == nullptr) {
      error = "volume " + std::to_string(volume_number) + " does not use the http scheme";
      return -1;
    }
    Dbg(dbg_ctl_cache_hosting, "Host Record: %p, Volume: %d, size: %ld", this, volume_number,
        static_cast<long>(match->size * STORE_BLOCK_SIZE));
    selected.push_back(match);
    total_stripes += match->num_vols;
  }

  if (total_stripes == 0) {
    error = "the listed volumes have no stripes";
    return -1;
  }

  type          = typ;
  num_cachevols = static_cast<int>(selected.size());
  num_vols      = total_stripes;
  cp            = static_cast<CacheVol **>(ats_malloc(num_cachevols * sizeof(CacheVol *)));
  stripes       = static_cast<StripeSM **>(ats_malloc(num_vols * sizeof(StripeSM *)));

  int counter = 0;

  for (int i = 0; i < num_cachevols; i++) {
    cp[i] = selected[i];
    for (int j = 0; j < selected[i]->num_vols; j++) {
      stripes[counter++] = selected[i]->stripes[j];
    }
  }
  ink_assert(counter == num_vols);

  build_vol_hash_table(this);
  return 0;
}

void
CacheHostRecord::UpdateMatch(CacheHostResult *r)
{
  r->record = this;
}

void
CacheHostRecord::Print() const
{
}

// Wrapper function for deleting CacheHostRecord from outside the cache module.
void
destroyCacheHostRecord(CacheHostRecord *rec)
{
  delete rec;
}

// Build a CacheHostRecord for a comma separated volume list, as the remap @volume= directive and
// proxy.config.cache.default_volumes give it.
CacheHostRecord *
createCacheHostRecord(const char *volume_str, char *errbuf, size_t errbufsize)
{
  if (!volume_str || !*volume_str) {
    snprintf(errbuf, errbufsize, "Empty volume specification");
    return nullptr;
  }

  auto const volumes = config::parse_volume_list(volume_str);

  if (!volumes.ok()) {
    std::string_view const reason =
      volumes.errata.empty() ? std::string_view{"invalid volume list"} : volumes.errata.front().text();

    snprintf(errbuf, errbufsize, "%.*s", static_cast<int>(reason.size()), reason.data());
    return nullptr;
  }

  auto        host_rec = std::make_unique<CacheHostRecord>();
  std::string error;

  if (host_rec->Init(volumes.value, CacheType::HTTP, error) != 0) {
    snprintf(errbuf, errbufsize, "%s", error.c_str());
    return nullptr;
  }

  Dbg(dbg_ctl_cache_hosting, "Created remap volume record with %d volumes, %d stripes", host_rec->num_cachevols,
      host_rec->num_vols);

  return host_rec.release();
}

bool
ConfigVol::Size::is_empty() const
{
  return absolute_value == 0 && !in_percent && percent == 0;
}

/**
  Complement missing volumes[].size and volumes[].spans[].size if there
 */
void
ConfigVolumes::complement()
{
  struct SizeTracker {
    int empty_node     = 0;
    int remaining_size = 100; ///< in percentage
  };

  SizeTracker                                  volume_tracker;
  std::unordered_map<std::string, SizeTracker> span_size_map;

  // Find missing size and remaining size in percentage
  for (ConfigVol *conf = cp_queue.head; conf != nullptr; conf = cp_queue.next(conf)) {
    if (!conf->spans.empty()) {
      for (const auto &span : conf->spans) {
        SizeTracker span_size;

        if (auto it = span_size_map.find(span.use); it != span_size_map.end()) {
          span_size = it->second;
        }

        if (span.size.is_empty()) {
          span_size.empty_node++;
        } else if (span.size.in_percent) {
          if (span_size.remaining_size < span.size.percent) {
            Error("Total volume size (in percent) exceeded 100%% - span.use=%s", span.use.c_str());
            continue;
          }

          span_size.remaining_size -= span.size.percent;
        }

        span_size_map.insert_or_assign(span.use, span_size);
      }
    } else {
      if (conf->size.is_empty()) {
        ++volume_tracker.empty_node;
      } else if (conf->size.in_percent) {
        if (volume_tracker.remaining_size < conf->size.percent) {
          Error("Total volume size (in percent) exceeded 100%%");
          continue;
        }
        volume_tracker.remaining_size -= conf->size.percent;
      }
    }
  }

  // If there're no missing size, do nothing
  if (volume_tracker.empty_node == 0 &&
      std::all_of(span_size_map.cbegin(), span_size_map.cend(), [](auto &it) { return it.second.empty_node == 0; })) {
    return;
  }

  // Set size
  for (ConfigVol *conf = cp_queue.head; conf != nullptr; conf = cp_queue.next(conf)) {
    if (!conf->spans.empty()) {
      for (auto &span : conf->spans) {
        if (span.size.is_empty()) {
          const SizeTracker &tracker = span_size_map[span.use];
          if (tracker.empty_node == 0) {
            continue;
          }
          span.size.in_percent = true;
          span.size.percent    = tracker.remaining_size / tracker.empty_node;
        }
      }
    } else {
      if (conf->size.is_empty() && volume_tracker.empty_node != 0) {
        conf->size.in_percent = true;
        conf->size.percent    = volume_tracker.remaining_size / volume_tracker.empty_node;
      }
    }
  }
}
