/** @file

  Implementation of Host Proxy routing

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
#include "iocore/eventsystem/EventProcessor.h"
#include "tsutil/ts_bw_format.h"
#include "proxy/HostStatus.h"
#include "iocore/eventsystem/Tasks.h"

#include "mgmt/rpc/jsonrpc/JsonRPC.h"
#include "shared/rpc/RPCRequests.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace
{
const std::string STATUS_LIST_KEY{"statusList"};
const std::string ERROR_LIST_KEY{"errorList"};
const std::string HOST_NAME_KEY{"hostname"};
const std::string STATUS_KEY{"status"};

/// How long to wait before retrying a failed save of the persistent store.
constexpr ink_hrtime SAVE_RETRY_DELAY = HRTIME_SECONDS(10);

struct HostCmdInfo {
  TSHostStatus             type{TSHostStatus::TS_HOST_STATUS_INIT};
  unsigned int             reasonType{Reason::MANUAL};
  std::vector<std::string> hosts;
  int                      time{0};
};

DbgCtl dbg_ctl_host_statuses{"host_statuses"};

// Always returns at least one element, and keeps empty elements so that callers can detect them.
std::vector<std::string_view>
split(std::string_view text, char delimiter)
{
  std::vector<std::string_view> parts;

  for (auto pos = text.find(delimiter); pos != std::string_view::npos; pos = text.find(delimiter)) {
    parts.push_back(text.substr(0, pos));
    text.remove_prefix(pos + 1);
  }
  parts.push_back(text);

  return parts;
}

// Succeeds only once all of content has reached stable storage. On failure errno holds the first error.
bool
write_and_sync(std::string const &path, std::string_view content)
{
  int const fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0666);

  if (fd < 0) {
    return false;
  }

  bool ok = true;
  while (ok && !content.empty()) {
    if (auto const n = write(fd, content.data(), content.size()); 0 < n) {
      content.remove_prefix(n);
    } else if (n == 0) {
      // No error is reported for a lack of progress, and retrying could block every later save.
      errno = EIO;
      ok    = false;
    } else if (errno != EINTR) {
      ok = false;
    }
  }
  ok = ok && fsync(fd) == 0;

  int const saved_errno = errno;
  if (close(fd) != 0) {
    if (ok) {
      return false;
    }
  }
  errno = saved_errno;
  return ok;
}

// Makes a rename of path durable. On failure errno holds the error.
bool
sync_directory_of(std::string const &path)
{
  auto const        slash = path.find_last_of('/');
  std::string const dir   = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
  int const         fd    = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

  if (fd < 0) {
    return false;
  }

  // Some file systems do not support syncing a directory. Nothing more can be done there, so it is not reported on
  // every save.
  bool const ok          = fsync(fd) == 0 || errno == EINVAL;
  int const  saved_errno = errno;
  close(fd);
  errno = saved_errno;
  return ok;
}

// Neither value can make the subtraction overflow, as both are non-negative, whereas adding the down time to a
// timestamp loaded from the file could. long long holds every time_t and unsigned int value.
bool
down_time_elapsed(time_t now, time_t marked_down, unsigned int down_time)
{
  return static_cast<long long>(now - marked_down) > static_cast<long long>(down_time);
}

// Succeeds only if all of text is a non-negative decimal number that is in range for T.
template <typename T>
bool
parse_number(std::string_view text, T &value)
{
  auto const end       = text.data() + text.size();
  auto const [ptr, ec] = std::from_chars(text.data(), end, value);

  return ec == std::errc{} && ptr == end && T{0} <= value;
}

} // namespace

swoc::Rv<YAML::Node> server_get_status(std::string_view const id, YAML::Node const &params);
swoc::Rv<YAML::Node> server_set_status(std::string_view const id, YAML::Node const &params);

HostStatRec::HostStatRec()
  : status(TS_HOST_STATUS_UP),
    reasons(0),
    active_marked_down(0),
    local_marked_down(0),
    manual_marked_down(0),
    self_detect_marked_down(0),
    active_down_time(0),
    local_down_time(0),
    manual_down_time(0){};

std::optional<HostStatRec>
HostStatRec::parse(std::string_view text, std::string &error)
{
  struct ReasonField {
    std::string_view name;
    unsigned int     reason;
    time_t HostStatRec::*marked_down;
    unsigned int HostStatRec::*down_time; // null if the reason has no duration.
  };
  static constexpr ReasonField REASON_FIELDS[] = {
    {"ACTIVE",      Reason::ACTIVE,      &HostStatRec::active_marked_down,      &HostStatRec::active_down_time},
    {"LOCAL",       Reason::LOCAL,       &HostStatRec::local_marked_down,       &HostStatRec::local_down_time },
    {"MANUAL",      Reason::MANUAL,      &HostStatRec::manual_marked_down,      &HostStatRec::manual_down_time},
    {"SELF_DETECT", Reason::SELF_DETECT, &HostStatRec::self_detect_marked_down, nullptr                       },
  };

  auto const fail = [&error](std::string_view what, std::string_view value) -> std::optional<HostStatRec> {
    error.assign(what).append(" '").append(value).append("'");
    return std::nullopt;
  };

  HostStatRec rec;
  auto const  fields = split(text, ',');

  if (fields[0] == host_status_name(TSHostStatus::TS_HOST_STATUS_UP)) {
    rec.status = TSHostStatus::TS_HOST_STATUS_UP;
  } else if (fields[0] == host_status_name(TSHostStatus::TS_HOST_STATUS_DOWN)) {
    rec.status = TSHostStatus::TS_HOST_STATUS_DOWN;
  } else {
    return fail("unsupported status", fields[0]);
  }

  if (fields.size() != 1 + std::size(REASON_FIELDS)) {
    return fail("wrong number of fields in", text);
  }

  // With the field count fixed, rejecting duplicates also guarantees that no reason is missing.
  unsigned int seen = 0;
  for (size_t i = 1; i < fields.size(); ++i) {
    auto const parts = split(fields[i], ':');
    auto const spec  = std::find_if(std::begin(REASON_FIELDS), std::end(REASON_FIELDS),
                                    [&parts](ReasonField const &f) { return f.name == parts[0]; });

    if (spec == std::end(REASON_FIELDS)) {
      return fail("unknown reason", fields[i]);
    }
    if (seen & spec->reason) {
      return fail("duplicate reason", fields[i]);
    }
    seen |= spec->reason;

    if (parts.size() != (spec->down_time ? 4 : 3)) {
      return fail("wrong number of values in", fields[i]);
    }
    if (parts[1] == ReasonStatus[1]) {
      rec.reasons |= spec->reason;
    } else if (parts[1] != ReasonStatus[0]) {
      return fail("unknown reason state in", fields[i]);
    }
    if (!parse_number(parts[2], rec.*(spec->marked_down)) || (spec->down_time && !parse_number(parts[3], rec.*(spec->down_time)))) {
      return fail("invalid number in", fields[i]);
    }
  }

  // Only a reason can expire or be cleared, so without one the host could stay out of service indefinitely.
  if (rec.status == TSHostStatus::TS_HOST_STATUS_DOWN && rec.reasons == 0) {
    return fail("down without a reason in", text);
  }
  // A leftover reason would stop the host from being marked up again after it is next marked down.
  if (rec.status == TSHostStatus::TS_HOST_STATUS_UP && rec.reasons != 0) {
    return fail("up with a down reason in", text);
  }

  return rec;
}

HostStatus::HostStatus()
{
  // register JSON-RPC methods.
  rpc::add_method_handler("admin_host_set_status", &server_set_status, &rpc::core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("admin_host_get_status", &server_get_status, &rpc::core_ats_rpc_service_provider_handle,
                          {{rpc::NON_RESTRICTED_API}});
}

HostStatus::~HostStatus()
{
  for (auto &&it : hosts_statuses) {
    ats_free(it.second);
  }
}

// loads host status persistent store file
void
HostStatus::loadFromPersistentStore()
{
  std::string fileStore = getHostStatusPersistentFilePath();

  if (access(fileStore.c_str(), R_OK) == 0) {
    loadFromFile(fileStore);
  }
}

void
HostStatus::loadFromFile(const std::string &path)
{
  YAML::Node statusList;

  try {
    YAML::Node const records = YAML::LoadFile(path);

    if (!records.IsMap() || !records["statuses"] || !records["statuses"].IsSequence()) {
      Warning("Error loading %s : no 'statuses' list found, no host statuses were restored", path.c_str());
      return;
    }
    statusList = records["statuses"];
  } catch (std::exception const &ex) {
    Warning("Error loading and decoding %s : %s", path.c_str(), ex.what());
    return;
  }

  for (size_t i = 0; i < statusList.size(); ++i) {
    std::string hostName;

    try {
      YAML::Node const host = statusList[i];

      if (!host.IsMap() || !host[HOST_NAME_KEY] || !host[STATUS_KEY]) {
        Warning("%s : ignoring entry %zu, a map with '%s' and '%s' is required", path.c_str(), i, HOST_NAME_KEY.c_str(),
                STATUS_KEY.c_str());
        continue;
      }
      hostName = host[HOST_NAME_KEY].as<std::string>();
      if (hostName.empty()) {
        Warning("%s : ignoring entry %zu, the hostname is empty", path.c_str(), i);
        continue;
      }

      std::string error;
      if (auto rec = HostStatRec::parse(host[STATUS_KEY].as<std::string>(), error); rec) {
        loadRecord(hostName, *rec);
      } else {
        Warning("%s : ignoring entry %zu for host '%s', which is treated as up until its status is set : %s", path.c_str(), i,
                hostName.c_str(), error.c_str());
      }
    } catch (std::exception const &ex) {
      Warning("%s : ignoring entry %zu for host '%s' : %s", path.c_str(), i, hostName.c_str(), ex.what());
    }
  }
}

// loads in host status record.
void
HostStatus::loadRecord(std::string_view name, HostStatRec &h)
{
  HostStatRec *host_stat = nullptr;
  Dbg(dbg_ctl_host_statuses, "loading host status record for %.*s", int(name.size()), name.data());
  {
    std::scoped_lock lock(host_status_rwlock);

    auto it = hosts_statuses.find(std::string(name));
    if (it == hosts_statuses.end()) {
      host_stat  = static_cast<HostStatRec *>(ats_malloc(sizeof(HostStatRec)));
      *host_stat = h;
      hosts_statuses.emplace(name, host_stat);
    }
  }
}

void
HostStatus::setHostStatus(const std::string_view name, TSHostStatus status, const unsigned int down_time,
                          const unsigned int requested_reason)
{
  if (status != TSHostStatus::TS_HOST_STATUS_UP && status != TSHostStatus::TS_HOST_STATUS_DOWN) {
    Warning("Ignoring unsupported status %d (%s) for host %.*s", static_cast<int>(status), host_status_name(status),
            static_cast<int>(name.size()), name.data());
    return;
  }

  // A down without a known reason would ignore its down time, and the loader rejects its record.
  unsigned int reason = requested_reason & Reason::ALL;
  if (reason == 0) {
    reason = Reason::MANUAL;
  }

  // update / insert status.
  // using the hash table pointer to store the TSHostStatus value.
  HostStatRec *host_stat = nullptr;
  {
    std::scoped_lock lock(host_status_rwlock);

    if (auto it = hosts_statuses.find(std::string(name)); it != hosts_statuses.end()) {
      host_stat = it->second;
    } else {
      host_stat = static_cast<HostStatRec *>(ats_malloc(sizeof(HostStatRec)));
      bzero(static_cast<void *>(host_stat), sizeof(HostStatRec));
      hosts_statuses.emplace(name, host_stat);
    }
    if (reason & Reason::ACTIVE) {
      Dbg(dbg_ctl_host_statuses, "for host %.*s set status: %s, Reason:ACTIVE", int(name.size()), name.data(),
          host_status_name(status));
      if (status == TSHostStatus::TS_HOST_STATUS_DOWN) {
        host_stat->active_marked_down  = time(0);
        host_stat->active_down_time    = down_time;
        host_stat->reasons            |= Reason::ACTIVE;
      } else {
        host_stat->active_marked_down = 0;
        host_stat->active_down_time   = 0;
        if (host_stat->reasons & Reason::ACTIVE) {
          host_stat->reasons ^= Reason::ACTIVE;
        }
      }
    }
    if (reason & Reason::LOCAL) {
      Dbg(dbg_ctl_host_statuses, "for host %.*s set status: %s, Reason:LOCAL", int(name.size()), name.data(),
          host_status_name(status));
      if (status == TSHostStatus::TS_HOST_STATUS_DOWN) {
        host_stat->local_marked_down  = time(0);
        host_stat->local_down_time    = down_time;
        host_stat->reasons           |= Reason::LOCAL;
      } else {
        host_stat->local_marked_down = 0;
        host_stat->local_down_time   = 0;
        if (host_stat->reasons & Reason::LOCAL) {
          host_stat->reasons ^= Reason::LOCAL;
        }
      }
    }
    if (reason & Reason::MANUAL) {
      Dbg(dbg_ctl_host_statuses, "for host %.*s set status: %s, Reason:MANUAL", int(name.size()), name.data(),
          host_status_name(status));
      if (status == TSHostStatus::TS_HOST_STATUS_DOWN) {
        host_stat->manual_marked_down  = time(0);
        host_stat->manual_down_time    = down_time;
        host_stat->reasons            |= Reason::MANUAL;
      } else {
        host_stat->manual_marked_down = 0;
        host_stat->manual_down_time   = 0;
        if (host_stat->reasons & Reason::MANUAL) {
          host_stat->reasons ^= Reason::MANUAL;
        }
      }
    }
    if (reason & Reason::SELF_DETECT) {
      Dbg(dbg_ctl_host_statuses, "for host %.*s set status: %s, Reason:SELF_DETECT", int(name.size()), name.data(),
          host_status_name(status));
      if (status == TSHostStatus::TS_HOST_STATUS_DOWN) {
        host_stat->self_detect_marked_down  = time(0);
        host_stat->reasons                 |= Reason::SELF_DETECT;
      } else {
        host_stat->self_detect_marked_down = 0;
        if (host_stat->reasons & Reason::SELF_DETECT) {
          host_stat->reasons ^= Reason::SELF_DETECT;
        }
      }
    }
    if (status == TSHostStatus::TS_HOST_STATUS_UP) {
      if (host_stat->reasons == 0) {
        host_stat->status = TSHostStatus::TS_HOST_STATUS_UP;
      }
      Dbg(dbg_ctl_host_statuses, "reasons: %d, status: %s", host_stat->reasons, host_status_name(host_stat->status));
    } else {
      host_stat->status = status;
      Dbg(dbg_ctl_host_statuses, "reasons: %d, status: %s", host_stat->reasons, host_status_name(host_stat->status));
    }
  }

  // log it.
  if (status == TSHostStatus::TS_HOST_STATUS_DOWN) {
    Note("Host %.*s has been marked down, down_time: %d - %s.", int(name.size()), name.data(), down_time,
         down_time == 0 ? "indefinitely." : "seconds.");
  } else {
    Note("Host %.*s has been marked up.", int(name.size()), name.data());
  }
}

// retrieve all host statuses.
void
HostStatus::getAllHostStatuses(std::vector<HostStatuses> &hosts)
{
  if (hosts_statuses.empty()) {
    return;
  }

  {
    ts::bravo::shared_lock<ts::bravo::shared_mutex> lock(host_status_rwlock);

    for (std::pair<std::string, HostStatRec *> hsts : hosts_statuses) {
      std::stringstream ss;
      HostStatuses      h;
      h.hostname = hsts.first;
      ss << *hsts.second;
      h.status = ss.str();
      hosts.push_back(std::move(h));
    }
  }
}

// retrieve the named host status.
HostStatRec *
HostStatus::getHostStatus(const std::string_view name)
{
  HostStatRec *_status = nullptr;
  time_t       now     = time(0);
  bool         lookup  = false;

  // if host_statuses is empty, just return
  // a nullptr as there is no need to lock
  // and search.  A return of nullptr indicates
  // to the caller that the host is available,
  // HOST_STATUS_UP.
  if (hosts_statuses.empty()) {
    return _status;
  }

  // the hash table value pointer has the TSHostStatus value.
  {
    ts::bravo::shared_lock<ts::bravo::shared_mutex> lock(host_status_rwlock);

    auto it = hosts_statuses.find(std::string(name));
    lookup  = it != hosts_statuses.end();
    if (lookup) {
      _status = it->second;
    }
  }

  // if the host was marked down and it's down_time has elapsed, mark it up.
  // Clearing reasons only through setHostStatus() keeps stale values from being written back. These checks do not hold
  // the lock, so a reason that another thread renews after its check can still be cleared.
  if (lookup && _status->status == TSHostStatus::TS_HOST_STATUS_DOWN) {
    if ((_status->reasons & Reason::ACTIVE) && _status->active_down_time > 0) {
      if (down_time_elapsed(now, _status->active_marked_down, _status->active_down_time)) {
        Dbg(dbg_ctl_host_statuses, "name: %.*s, now: %ld, down_time: %d, marked_down: %ld, reason: %s", int(name.size()),
            name.data(), now, _status->active_down_time, _status->active_marked_down, Reason::ACTIVE_REASON);
        setHostStatus(name, TSHostStatus::TS_HOST_STATUS_UP, 0, Reason::ACTIVE);
      }
    }
    if ((_status->reasons & Reason::LOCAL) && _status->local_down_time > 0) {
      if (down_time_elapsed(now, _status->local_marked_down, _status->local_down_time)) {
        Dbg(dbg_ctl_host_statuses, "name: %.*s, now: %ld, down_time: %d, marked_down: %ld, reason: %s", int(name.size()),
            name.data(), now, _status->local_down_time, _status->local_marked_down, Reason::LOCAL_REASON);
        setHostStatus(name, TSHostStatus::TS_HOST_STATUS_UP, 0, Reason::LOCAL);
      }
    }
    if ((_status->reasons & Reason::MANUAL) && _status->manual_down_time > 0) {
      if (down_time_elapsed(now, _status->manual_marked_down, _status->manual_down_time)) {
        Dbg(dbg_ctl_host_statuses, "name: %.*s, now: %ld, down_time: %d, marked_down: %ld, reason: %s", int(name.size()),
            name.data(), now, _status->manual_down_time, _status->manual_marked_down, Reason::MANUAL_REASON);
        setHostStatus(name, TSHostStatus::TS_HOST_STATUS_UP, 0, Reason::MANUAL);
      }
    }
  }

  return _status;
}

namespace YAML
{
template <> struct convert<HostCmdInfo> {
  static bool
  decode(const Node &node, HostCmdInfo &rhs)
  {
    if (auto n = node["operation"]) {
      auto const &str = n.as<std::string>();
      if (str == "up") {
        rhs.type = TSHostStatus::TS_HOST_STATUS_UP;
      } else if (str == "down") {
        rhs.type = TSHostStatus::TS_HOST_STATUS_DOWN;
      } else {
        // unknown.
        return false;
      }
    } else {
      return false;
    }

    if (auto n = node["host"]; n.IsSequence() && n.size()) {
      for (auto &&it : n) {
        rhs.hosts.push_back(it.as<std::string>());
      }
    } else {
      return false;
    }

    if (auto n = node["reason"]) {
      auto reasonStr = n.as<std::string>();
      rhs.reasonType = Reason::getReason(reasonStr.c_str());
    } // manual by default.

    if (auto n = node["time"]) {
      rhs.time = std::stoi(n.as<std::string>());
      if (rhs.time < 0) {
        return false;
      }
    } else {
      return false;
    }

    return true;
  }
};
} // namespace YAML

// JSON-RPC method to retrieve host status information.
swoc::Rv<YAML::Node>
server_get_status(std::string_view /* id ATS_UNUSED */, YAML::Node const &params)
{
  namespace err = rpc::handlers::errors;
  swoc::Rv<YAML::Node> resp;
  YAML::Node           statusList{YAML::NodeType::Sequence}, errorList{YAML::NodeType::Sequence};

  try {
    if (!params.IsNull() && params.size() > 0) { // returns host statuses for just the ones asked for.
      for (YAML::const_iterator it = params.begin(); it != params.end(); ++it) {
        YAML::Node   host{YAML::NodeType::Map};
        auto         name     = it->as<std::string>();
        HostStatRec *host_rec = nullptr;
        HostStatus  &hs       = HostStatus::instance();
        host_rec              = hs.getHostStatus(name);
        if (host_rec == nullptr) {
          Dbg(dbg_ctl_host_statuses, "no record for %s was found", name.c_str());
          errorList.push_back("no record for " + name + " was found");
          continue;
        } else {
          std::stringstream s;
          s << *host_rec;
          host[HOST_NAME_KEY] = name;
          host[STATUS_KEY]    = s.str();
          statusList.push_back(host);
          Dbg(dbg_ctl_host_statuses, "hostname: %s, status: %s", name.c_str(), s.str().c_str());
        }
      }
    } else { // return all host statuses.
      std::vector<HostStatuses> hostInfo;
      HostStatus               &hs = HostStatus::instance();
      hs.getAllHostStatuses(hostInfo);
      for (auto &h : hostInfo) {
        YAML::Node host{YAML::NodeType::Map};
        host[HOST_NAME_KEY] = h.hostname;
        host[STATUS_KEY]    = h.status;
        statusList.push_back(host);
      }
    }
  } catch (std::exception const &ex) {
    Dbg(dbg_ctl_host_statuses, "Got an error decoding the parameters: %s", ex.what());
    errorList.push_back("Error decoding parameters : " + std::string(ex.what()));
  }

  resp.result()[STATUS_LIST_KEY] = statusList;
  resp.result()[ERROR_LIST_KEY]  = errorList;

  return resp;
}

// JSON-RPC method to mark up or down a host.
swoc::Rv<YAML::Node>
server_set_status(std::string_view id, YAML::Node const &params)
{
  Dbg(dbg_ctl_host_statuses, "id=%s", id.data());
  namespace err = rpc::handlers::errors;
  swoc::Rv<YAML::Node> resp;

  try {
    if (!params.IsNull()) {
      auto cmdInfo = params.as<HostCmdInfo>();

      for (auto const &name : cmdInfo.hosts) {
        HostStatus &hs       = HostStatus::instance();
        std::string statName = stat_prefix + name;
        Dbg(dbg_ctl_host_statuses, "marking server %s : %s", name.c_str(),
            (cmdInfo.type == TSHostStatus::TS_HOST_STATUS_UP ? "up" : "down"));
        hs.setHostStatus(name.c_str(), cmdInfo.type, cmdInfo.time, cmdInfo.reasonType);
      }
    } else {
      resp.errata().assign(std::error_code{rpc::handlers::errors::Codes::SERVER}).note("Invalid input parameters, null");
    }

    // schedule a write to the persistent store.
    Dbg(dbg_ctl_host_statuses, "updating persistent store");
    if (HostStatus::instance().markSaveNeeded()) {
      eventProcessor.schedule_imm(HostStatusSync::new_instance(), ET_TASK);
    }
  } catch (std::exception const &ex) {
    Dbg(dbg_ctl_host_statuses, "Got an error HostCmdInfo decoding: %s", ex.what());
    resp.errata()
      .assign(std::error_code{rpc::handlers::errors::Codes::SERVER})
      .note("Error found during host status set: {}", ex.what());
  }
  return resp;
}

bool
HostStatus::saveToFile(const std::string &path)
{
  std::scoped_lock lock(save_mutex);

  YAML::Node                records{YAML::NodeType::Map};
  YAML::Node                statusList{YAML::NodeType::Sequence};
  std::vector<HostStatuses> statuses;

  getAllHostStatuses(statuses);
  for (auto const &h : statuses) {
    YAML::Node host{YAML::NodeType::Map};
    host[HOST_NAME_KEY] = h.hostname;
    host[STATUS_KEY]    = h.status;
    statusList.push_back(host);
  }
  records["statuses"] = statusList;

  std::stringstream content;
  content << records << '\n';

  // A rename is only atomic within a file system, so the temporary file has to be in the same directory.
  std::string const tmp_path = path + ".tmp";

  if (!write_and_sync(tmp_path, content.str())) {
    Warning("failed to write %s, %s was not updated : %s", tmp_path.c_str(), path.c_str(), strerror(errno));
    unlink(tmp_path.c_str());
    return false;
  }
  if (rename(tmp_path.c_str(), path.c_str()) != 0) {
    Warning("failed to rename %s to %s : %s", tmp_path.c_str(), path.c_str(), strerror(errno));
    unlink(tmp_path.c_str());
    return false;
  }
  // The new content is already in place, so a failure here only risks losing this save to a power failure.
  if (!sync_directory_of(path)) {
    Warning("failed to sync the directory of %s, the update may not survive a power failure : %s", path.c_str(), strerror(errno));
  }
  return true;
}

bool
HostStatus::markSaveNeeded()
{
  save_dirty = true;
  return !save_scheduled.exchange(true);
}

HostStatus::SaveOutcome
HostStatus::savePending(const std::string &path)
{
  // Cleared before the snapshot, so a change that the snapshot might miss sets it again.
  save_dirty = false;
  if (!saveToFile(path)) {
    save_dirty = true;
    return SaveOutcome::RETRY;
  }
  save_scheduled = false;

  // A change that saw save_scheduled still set relies on this check to be saved.
  return save_dirty && !save_scheduled.exchange(true) ? SaveOutcome::AGAIN : SaveOutcome::DONE;
}

void
HostStatusSync::sync_task()
{
  // Scheduled rather than repeated here, so that a steady stream of changes does not hold this task thread.
  switch (HostStatus::instance().savePending(hostRecordsFile)) {
  case HostStatus::SaveOutcome::DONE:
    break;
  case HostStatus::SaveOutcome::AGAIN:
    eventProcessor.schedule_imm(HostStatusSync::new_instance(), ET_TASK);
    break;
  case HostStatus::SaveOutcome::RETRY:
    // Delayed so that a lasting failure, such as a full or read-only file system, neither spins nor floods the log.
    eventProcessor.schedule_in(HostStatusSync::new_instance(), SAVE_RETRY_DELAY, ET_TASK);
    break;
  }
}
