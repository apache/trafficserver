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
 *  HostStatus.h - Interface to Host Status System
 *
 *
 ****************************************************************************/

#pragma once
#include "iocore/eventsystem/Continuation.h"
#include "iocore/eventsystem/Event.h"
#include "records/RecCore.h"
#include "tscore/Filenames.h"
#include "tscore/Layout.h"
#include "tsutil/Bravo.h"

#include <atomic>
#include <ctime>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sstream>
#include <unordered_map>

// host_status stats prefix.
static const std::string stat_prefix = "proxy.process.host_status.";

static const constexpr char *HostStatusNames[3] = {"HOST_STATUS_INIT", "HOST_STATUS_DOWN", "HOST_STATUS_UP"};
static const constexpr char *ReasonStatus[2]    = {"UP", "DOWN"};

/** Printable name for a host status.
 *
 * Safe for any value. Values outside the enumeration yield a name that HostStatRec::parse() rejects, so a corrupt
 * status cannot be restored from the persistent store.
 */
inline const char *
host_status_name(TSHostStatus status)
{
  auto const idx = static_cast<unsigned int>(status);

  return idx < std::size(HostStatusNames) ? HostStatusNames[idx] : "HOST_STATUS_INVALID";
}

struct Reason {
  static constexpr const unsigned int ACTIVE      = 0x1;
  static constexpr const unsigned int LOCAL       = 0x2;
  static constexpr const unsigned int MANUAL      = 0x4;
  static constexpr const unsigned int SELF_DETECT = 0x8;
  static constexpr const unsigned int ALL         = 0xf;

  static constexpr const char *ACTIVE_REASON      = "active";
  static constexpr const char *LOCAL_REASON       = "local";
  static constexpr const char *MANUAL_REASON      = "manual";
  static constexpr const char *SELF_DETECT_REASON = "self_detect";
  static constexpr const char *ALL_REASON         = "all";

  static constexpr const char *reasons[3] = {ACTIVE_REASON, LOCAL_REASON, MANUAL_REASON};

  static bool
  validReason(const char *reason)
  {
    for (const char *i : reasons) {
      if (strcmp(i, reason) == 0) {
        return true;
      }
    }
    return false;
  }

  static unsigned int
  getReason(const char *reason_str)
  {
    if (strcmp(reason_str, ACTIVE_REASON) == 0) {
      return ACTIVE;
    } else if (strcmp(reason_str, LOCAL_REASON) == 0) {
      return LOCAL;
    } else if (strcmp(reason_str, MANUAL_REASON) == 0) {
      return MANUAL;
    } else if (strcmp(reason_str, SELF_DETECT_REASON) == 0) {
      return SELF_DETECT;
    } else if (strcmp(reason_str, ALL_REASON) == 0) {
      return ALL;
    }
    // default is MANUAL
    return MANUAL;
  }
};

struct HostStatuses {
  std::string hostname;
  std::string status;
};

// host status POD
struct HostStatRec {
  TSHostStatus status{TSHostStatus::TS_HOST_STATUS_INIT};
  unsigned int reasons{0};
  // time the host was marked down for a given reason.
  time_t active_marked_down{0};
  time_t local_marked_down{0};
  time_t manual_marked_down{0};
  time_t self_detect_marked_down{0};
  // number of seconds that the host should be marked down for a given reason.
  unsigned int active_down_time{0};
  unsigned int local_down_time{0};
  unsigned int manual_down_time{0};

  HostStatRec();

  /** Parse the serialized form produced by the stream insertion operator.
   *
   * Only the operational statuses, UP and DOWN, are accepted. Each reason must be present exactly once.
   * A DOWN record must have at least one reason that is down, and an UP record must have none.
   *
   * @param text Status value of one host_records.yaml entry.
   * @param error Set to the cause when @a text is rejected, otherwise unmodified.
   * @return Empty if any part of @a text is malformed, so a record is never partially restored.
   */
  static std::optional<HostStatRec> parse(std::string_view text, std::string &error);

  HostStatRec(const HostStatRec &src)
  {
    status                  = src.status;
    reasons                 = src.reasons;
    active_marked_down      = src.active_marked_down;
    active_down_time        = src.active_down_time;
    local_marked_down       = src.local_marked_down;
    local_down_time         = src.local_down_time;
    manual_marked_down      = src.manual_marked_down;
    manual_down_time        = src.manual_down_time;
    self_detect_marked_down = src.self_detect_marked_down;
  }
  ~HostStatRec() {}

  HostStatRec &operator=(const HostStatRec &source) = default;

  // serialize this HostStatusRec
  std::stringstream &
  operator<<(std::stringstream &os)
  {
    return os << *this;
  }

  // serialize a HostStatRec
  friend std::stringstream &
  operator<<(std::stringstream &os, HostStatRec &hs)
  {
    unsigned int r = hs.getReasonState(Reason::ACTIVE);
    os << host_status_name(hs.status);
    os << ",ACTIVE:" << ReasonStatus[r] << ":" << hs.active_marked_down << ":" << hs.active_down_time;
    r = hs.getReasonState(Reason::LOCAL);
    os << ",LOCAL:" << ReasonStatus[r] << ":" << hs.local_marked_down << ":" << hs.local_down_time;
    r = hs.getReasonState(Reason::MANUAL);
    os << ",MANUAL:" << ReasonStatus[r] << ":" << hs.manual_marked_down << ":" << hs.manual_down_time;
    r = hs.getReasonState(Reason::SELF_DETECT);
    os << ",SELF_DETECT:" << ReasonStatus[r] << ":" << hs.self_detect_marked_down;

    return os;
  }

  inline unsigned int
  getReasonState(unsigned int reason)
  {
    unsigned int r = 0;
    if (reasons == 0) {
      r = 0;
    } else if (reasons & reason) {
      r = 1;
    }
    return r;
  }
};

/** Status of a host for the purpose of selecting it.
 *
 * Only an explicit DOWN makes a host ineligible, so that a missing record or an unexpected status cannot keep a
 * working host out of service.
 *
 * @param rec Record for the host, or null if it has none.
 * @return Either UP or DOWN.
 */
inline TSHostStatus
effective_host_status(HostStatRec const *rec)
{
  return rec && rec->status == TSHostStatus::TS_HOST_STATUS_DOWN ? TSHostStatus::TS_HOST_STATUS_DOWN :
                                                                   TSHostStatus::TS_HOST_STATUS_UP;
}

class HostStatusSync : public Continuation
{
private:
  HostStatusSync()
  {
    getHostStatusPersistentFilePath();

    SET_HANDLER(&HostStatusSync::mainEvent);
  }

  ~HostStatusSync() = default;

public:
  HostStatusSync(HostStatusSync const &) = delete;

  std::string hostRecordsFile;

  static HostStatusSync *
  new_instance()
  {
    return new HostStatusSync;
  }

  void sync_task();
  void
  getHostStatusPersistentFilePath()
  {
    std::string rundir(RecConfigReadRuntimeDir());
    hostRecordsFile = Layout::relative_to(rundir, ts::filename::HOST_RECORDS);
  }

  // Deletes instance.
  int
  mainEvent(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    sync_task();

    delete this;

    return EVENT_DONE;
  }
};

/**
 * Singleton placeholder for next hop status.
 */
struct HostStatus {
  ~HostStatus();

  static HostStatus &
  instance()
  {
    static HostStatus instance;
    return instance;
  }

  /** Update the status of a host, creating its record if needed.
   *
   * @param name Host name or IP address of the parent, as parent selection looks it up.
   * @param status Must be UP or DOWN. Any other value is logged and ignored, leaving existing state untouched.
   * @param down_time Seconds until the host is eligible to be marked up again, 0 for indefinitely.
   * @param reason Bitwise OR of @c Reason values the update applies to. Unknown bits are ignored, and MANUAL applies if
   * no known reason is given.
   */
  void setHostStatus(const std::string_view name, const TSHostStatus status, const unsigned int down_time,
                     const unsigned int reason);
  void loadFromPersistentStore();

  /** Load host records from a YAML file.
   *
   * Entries are independent: a malformed entry is logged and skipped. A skipped host has no record, which callers
   * treat as UP, until its status is next set.
   *
   * @param path File to read. It is never modified.
   */
  void loadFromFile(const std::string &path);

  /** Atomically replace a YAML file with the current host records.
   *
   * Saves are serialized, and each takes its snapshot after its turn begins, so an older snapshot never replaces a
   * newer one. Readers see either the previous content or the complete new content. Failures are logged and leave
   * the previous content in place.
   *
   * @param path File to replace. Its directory must be writable, as it also holds the temporary file.
   * @return Whether the file was replaced. It survives a power failure as well, unless a warning reports that its
   * directory could not be synced.
   */
  bool saveToFile(const std::string &path);

  /** Record that the host records changed and must be saved.
   *
   * Saves are coalesced so that a burst of changes cannot occupy every task thread: at most one save is outstanding.
   *
   * @return Whether the caller must schedule a call to savePending(). Otherwise the outstanding save covers this change.
   */
  bool markSaveNeeded();

  /** Run the outstanding save requested through markSaveNeeded().
   *
   * @param path File to replace, as for saveToFile().
   * @return Whether a change arrived too late to be included, in which case the caller must schedule another call.
   */
  bool savePending(const std::string &path);

  void         loadRecord(std::string_view name, HostStatRec &h);
  HostStatRec *getHostStatus(const std::string_view name);
  void         getAllHostStatuses(std::vector<HostStatuses> &hosts);
  std::string
  getHostStatusPersistentFilePath()
  {
    std::string rundir(RecConfigReadRuntimeDir());
    return Layout::relative_to(rundir, ts::filename::HOST_RECORDS);
  }

private:
  HostStatus();
  HostStatus(const HostStatus &obj)         = delete;
  HostStatus &operator=(HostStatus const &) = delete;

  // next hop status, key is hostname or ip string, data is HostStatRec
  std::unordered_map<std::string, HostStatRec *> hosts_statuses;

  ts::bravo::shared_mutex host_status_rwlock;

  // Held for the whole of a save, including file I/O, so it must never be acquired with host_status_rwlock held.
  std::mutex save_mutex;

  // Set by a change, and cleared just before a save takes its snapshot.
  std::atomic<bool> save_dirty{false};
  // Set from when a save is scheduled until it has finished.
  std::atomic<bool> save_scheduled{false};
};
