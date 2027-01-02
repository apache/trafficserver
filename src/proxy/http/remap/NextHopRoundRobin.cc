/** @file

  Implementation of various round robin nexthop selections strategies.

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

#include <algorithm>
#include <mutex>
#include <yaml-cpp/yaml.h>

#include "proxy/http/HttpSM.h"
#include "proxy/http/remap/NextHopRoundRobin.h"

/// Advance within a transaction's traversal, returning false once every group is exhausted.
static bool
advanceNextHop(std::vector<std::vector<std::shared_ptr<HostRecord>>> const &host_groups, uint32_t groups, NHRingMode ring_mode,
               uint32_t start_parent, uint32_t &cur_grp, uint32_t &cur_hst)
{
  auto const cur_size  = host_groups[cur_grp].size();
  auto const cur_start = cur_grp == 0 ? start_parent : 0;

  if (ring_mode == NHRingMode::ALTERNATE_RING && groups > 1) {
    // Only the primary group rotates its starting host. Each group contributes at most one host per round.
    auto   round    = (cur_hst + cur_size - cur_start) % cur_size;
    size_t max_size = 0;

    for (auto const &group : host_groups) {
      max_size = std::max(max_size, group.size());
    }
    for (;;) {
      if (++cur_grp >= groups) {
        cur_grp = 0;
        if (++round >= max_size) {
          return false;
        }
      }
      auto const size = host_groups[cur_grp].size();

      if (round < size) {
        cur_hst = ((cur_grp == 0 ? start_parent : 0) + round) % size;
        return true;
      }
    }
  }

  cur_hst = (cur_hst + 1) % cur_size;
  if (cur_hst != cur_start) {
    return true;
  }
  while (++cur_grp < groups) {
    if (!host_groups[cur_grp].empty()) {
      cur_hst = 0;
      return true;
    }
  }
  return false;
}

NextHopRoundRobin::~NextHopRoundRobin()
{
  NH_Dbg(NH_DBG_CTL, "destructor called for strategy named: %s", strategy_name.c_str());
}

void
NextHopRoundRobin::findNextHop(TSHttpTxn txnp, void * /* ih ATS_UNUSED */, time_t now)
{
  HttpSM                     *sm             = reinterpret_cast<HttpSM *>(txnp);
  ParentResult               *result         = &sm->t_state.parent_result;
  HttpRequestData             request_info   = sm->t_state.request_data;
  int64_t                     sm_id          = sm->sm_id;
  int64_t                     fail_threshold = sm->t_state.txn_conf->parent_fail_threshold;
  int64_t                     retry_time     = sm->t_state.txn_conf->parent_retry_time;
  bool const                  firstcall      = result->line_number == -1 || result->result == ParentResultType::UNDEFINED;
  bool                        parentUp       = false;
  bool                        parentRetry    = false;
  uint32_t                    cur_hst_index  = 0;
  uint32_t                    cur_grp_index  = 0;
  std::shared_ptr<HostRecord> cur_host;
  HostStatus                 &pStatus   = HostStatus::instance();
  TSHostStatus                host_stat = TSHostStatus::TS_HOST_STATUS_UP;

  auto exhausted = [this, result]() {
    result->result      = go_direct ? ParentResultType::DIRECT : ParentResultType::FAIL;
    result->hostname    = nullptr;
    result->port        = 0;
    result->retry       = false;
    result->wrap_around = true;
  };

  if (groups == 0 || host_groups[0].empty()) {
    return exhausted();
  }

  if (firstcall) {
    auto const hst_size = host_groups[0].size();

    // distance is the index into the strategies map, this is the equivalent to the old line_number in parent.config.
    result->line_number = distance;
    NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] first call , cur_grp_index: %d, cur_hst_index: %d, distance: %d", sm_id, cur_grp_index,
           cur_hst_index, distance);
    switch (policy_type) {
    case NHPolicyType::FIRST_LIVE:
      result->start_parent = cur_hst_index = 0;
      break;
    case NHPolicyType::RR_STRICT: {
      std::lock_guard<std::mutex> lock(_mutex);
      cur_hst_index = result->start_parent = this->hst_index;
      this->hst_index                      = (this->hst_index + 1) % hst_size;
    } break;
    case NHPolicyType::RR_IP:
      if (request_info.get_client_ip() != nullptr) {
        cur_hst_index = result->start_parent = ntohl(ats_ip_hash(request_info.get_client_ip())) % hst_size;
      } else {
        result->start_parent = cur_hst_index = 0;
      }
      break;
    case NHPolicyType::RR_LATCHED:
      cur_hst_index = result->start_parent = latched_index.load(std::memory_order_relaxed);
      break;
    default:
      ink_assert(0);
      break;
    }
    NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] first call, cur_grp_index: %d, cur_hst_index: %d", sm_id, cur_grp_index, cur_hst_index);
  } else {
    cur_grp_index = result->last_group;
    cur_hst_index = result->last_parent;
    if (result->wrap_around ||
        !advanceNextHop(host_groups, groups, ring_mode, result->start_parent, cur_grp_index, cur_hst_index)) {
      return exhausted();
    }
    NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] next call, cur_grp_index: %d, cur_hst_index: %d, distance: %d", sm_id, cur_grp_index,
           cur_hst_index, distance);
  }

  do {
    cur_host         = host_groups[cur_grp_index][cur_hst_index];
    HostStatRec *hst = pStatus.getHostStatus(cur_host->hostname.c_str());
    host_stat        = (hst) ? hst->status : TSHostStatus::TS_HOST_STATUS_UP;
    // if the config ignore_self_detect is set to true and the host is down due to SELF_DETECT reason
    // ignore the down status and mark it as available
    if (ignore_self_detect && (hst && hst->status == TS_HOST_STATUS_DOWN)) {
      if (hst->reasons == Reason::SELF_DETECT) {
        host_stat = TS_HOST_STATUS_UP;
      }
    }

    NH_Dbg(NH_DBG_CTL,
           "[%" PRIu64 "] Selected a parent, %s,  failCount (failedAt: %" PRIdMAX " failCount: %d), FailThreshold: %" PRIu64
           ", request_info->xact_start: %ld",
           sm_id, cur_host->hostname.c_str(), (intmax_t)cur_host->failedAt, cur_host->failCount.load(), fail_threshold,
           request_info.xact_start);
    // check if 'cur_host' is available, mark it up if it is.
    if ((cur_host->failedAt == 0) || (cur_host->failCount.load() < fail_threshold)) {
      if (cur_host->available.load() && host_stat == TS_HOST_STATUS_UP) {
        NH_Dbg(NH_DBG_CTL,
               "[%" PRIu64 "] Selecting a parent, %s,  due to little failCount (failedAt: %" PRIdMAX
               " failCount: %d), FailThreshold: %" PRIu64,
               sm_id, cur_host->hostname.c_str(), (intmax_t)cur_host->failedAt, cur_host->failCount.load(), fail_threshold);
        parentUp = true;
      }
    } else { // if not available, check to see if it can be retried.  If so, set the retry flag and temporarily mark it as
             // available.
      if (now == 0) {
        now = time(nullptr);
      }
      bool retryable = false;
      if (host_stat == TS_HOST_STATUS_UP) {
        // Only one transaction can claim the retry slot for this timestamp.
        time_t observed = cur_host->failedAt.load();

        if ((observed + retry_time) < now && cur_host->failedAt.compare_exchange_strong(observed, now - retry_time)) {
          retryable = true;
        }
      }
      if (retryable) {
        // Reuse the parent
        parentUp    = true;
        parentRetry = true;
        NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "]  NextHop marked for retry %s:%d", sm_id, cur_host->hostname.c_str(),
               host_groups[cur_grp_index][cur_hst_index]->getPort(scheme));
      } else { // not retryable or available.
        parentUp = false;
      }
    }
    NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] parentUp: %s, hostname: %s, host status: %s", sm_id, parentUp ? "true" : "false",
           cur_host->hostname.c_str(), HostStatusNames[host_stat]);

    // The selected host is available or retryable, return the search result.
    if (parentUp == true && host_stat != TS_HOST_STATUS_DOWN) {
      NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] status for %s: %s", sm_id, cur_host->hostname.c_str(), HostStatusNames[host_stat]);
      result->result      = ParentResultType::SPECIFIED;
      result->hostname    = cur_host->hostname.c_str();
      result->port        = cur_host->getPort(scheme);
      result->last_parent = cur_hst_index;
      result->last_group  = cur_grp_index;
      result->retry       = parentRetry;
      if (policy_type == NHPolicyType::RR_LATCHED && cur_grp_index == 0) {
        latched_index.store(cur_hst_index, std::memory_order_relaxed);
      }
      ink_assert(result->hostname != nullptr);
      ink_assert(result->port != 0);
      NH_Dbg(NH_DBG_CTL, "[%" PRIu64 "] Chosen parent = %s.%d", sm_id, result->hostname, result->port);
      return;
    }
  } while (advanceNextHop(host_groups, groups, ring_mode, result->start_parent, cur_grp_index, cur_hst_index));

  exhausted();
}
