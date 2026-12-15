/** @file

  Unit tests for time-based log rolling.

  LogObject::roll_files() takes the current time as an argument, so these tests
  drive it across a synthetic midnight rather than waiting out a real rolling
  interval. The AuTest harness turns rolling off (a test running across 00:00
  must not have its logs renamed under it), so this is where automatic rolling
  itself is covered.

  @section license License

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

#include <catch2/catch_test_macros.hpp>

#include "iocore/eventsystem/IOBuffer.h"
#include "iocore/utils/Machine.h"
#include "proxy/logging/Log.h"
#include "proxy/logging/LogConfig.h"
#include "proxy/logging/LogFile.h"
#include "proxy/logging/LogFormat.h"
#include "proxy/logging/LogObject.h"

#include <unistd.h>

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
constexpr int ONE_DAY = 86400;

/// January @a day, 2030, at @a hour : @a min : @a sec. The fixture runs the process in UTC, so this
/// is also the local time seconds_to_next_roll() sees. A fixed date in a fixed zone keeps every
/// boundary real: in some zones a DST change skips local midnight itself, and the real clock
/// could pass midnight between two calls.
time_t
at(int day, int hour, int min, int sec)
{
  struct tm t = {};

  t.tm_year = 2030 - 1900;
  t.tm_mon  = 0;
  t.tm_mday = day;
  t.tm_hour = hour;
  t.tm_min  = min;
  t.tm_sec  = sec;
  return timegm(&t);
}

/// The roll-name timestamp BaseLogFile appends for @a t.
std::string
roll_stamp(time_t t)
{
  struct tm lt;
  char      buf[64];
  localtime_r(&t, &lt);
  strftime(buf, sizeof(buf), "%Y%m%d.%Hh%Mm%Ss", &lt);
  return buf;
}

std::string
slurp(const fs::path &path)
{
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<fs::path>
rolled_files(const fs::path &dir)
{
  std::vector<fs::path> out;
  for (const auto &entry : fs::directory_iterator(dir)) {
    if (entry.path().extension() == ".old") {
      out.push_back(entry.path());
    }
  }
  return out;
}

/// A fresh directory per test case, and the process-wide logging state the
/// LogObject and LogFile code reads.
struct RollingFixture {
  fs::path                   dir;
  std::unique_ptr<LogConfig> cfg; // built after Machine::init, which its constructor needs

  explicit RollingFixture(const char *name)
  {
    static bool initialized = false;
    if (!initialized) {
      setenv("TZ", "UTC", 1);
      tzset();
      init_buffer_allocators(0);
      Machine::init("localhost", nullptr);
      Log::init_fields();
      LogConfig::register_stat_callbacks(); // opening and rolling a log file bumps log metrics
      initialized = true;
    }
    cfg         = std::make_unique<LogConfig>();
    Log::config = cfg.get();
    dir         = fs::temp_directory_path() / (std::string("test_LogRolling.") + name + "." + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
  }

  ~RollingFixture()
  {
    Log::config = nullptr;
    fs::remove_all(dir);
  }
};

/// An ASCII log object that rolls daily at local midnight, as the defaults do,
/// and reopens its file after each roll.
std::unique_ptr<LogObject>
make_daily_object(RollingFixture &fx, Log::RollingEnabledValues rolling_enabled)
{
  LogFormat fmt("rolltest", "%<cqu>");
  REQUIRE(fmt.valid());
  return std::make_unique<LogObject>(
    fx.cfg.get(), &fmt, fx.dir.c_str(), "roll_test", LOG_FILE_ASCII, nullptr, rolling_enabled, 1, ONE_DAY,
    /* rolling_offset_hr */ 0, /* rolling_size_mb */ 0, /* auto_created */ false, /* rolling_max_count */ 0,
    /* rolling_min_count */ 0, /* reopen_after_rolling */ true, /* pipe_buffer_size */ 0, /* fast */ true);
}

void
append(const fs::path &path, const std::string &line)
{
  std::ofstream out(path, std::ios::app);
  out << line << '\n';
}
} // namespace

TEST_CASE("roll_files rolls a daily log at local midnight, and only once", "[logging][rolling]")
{
  RollingFixture fx("daily");
  auto           obj = make_daily_object(fx, Log::ROLL_ON_TIME_ONLY);
  fs::path       log = fx.dir / "roll_test.log";

  REQUIRE(fs::exists(log)); // reopen_after_rolling opens it up front
  append(log, "before midnight");

  // Years ahead, so the object's own "last rolled" time (now) is far behind.
  time_t before     = at(1, 23, 59, 59);
  time_t after      = at(2, 0, 0, 1);
  time_t shortly    = at(2, 0, 0, 5);
  time_t next_night = at(3, 0, 0, 1);

  CHECK(obj->roll_files(before) == 0);
  CHECK(rolled_files(fx.dir).empty());

  REQUIRE(obj->roll_files(after) == 1);
  auto rolled = rolled_files(fx.dir);
  REQUIRE(rolled.size() == 1);
  CHECK(rolled[0].filename().string().find(roll_stamp(after) + ".old") != std::string::npos);
  CHECK(slurp(rolled[0]) == "before midnight\n");

  // The original name is a new, empty file, ready for the next record.
  REQUIRE(fs::exists(log));
  CHECK(fs::file_size(log) == 0);

  // A second periodic check inside the same boundary window must not roll again.
  CHECK(obj->roll_files(shortly) == 0);
  CHECK(rolled_files(fx.dir).size() == 1);

  // The next midnight rolls again.
  append(log, "the next day");
  CHECK(obj->roll_files(next_night) == 1);
  CHECK(rolled_files(fx.dir).size() == 2);
}

TEST_CASE("rolling_enabled 0 never rolls, even at midnight", "[logging][rolling]")
{
  RollingFixture fx("disabled");
  auto           obj = make_daily_object(fx, Log::NO_ROLLING);
  fs::path       log = fx.dir / "roll_test.log";

  append(log, "kept");
  CHECK(obj->roll_files(at(2, 0, 0, 1)) == 0);
  CHECK(rolled_files(fx.dir).empty());
  CHECK(slurp(log) == "kept\n");
}

TEST_CASE("a record written after a roll lands in the new file", "[logging][rolling]")
{
  RollingFixture fx("reopen");
  fs::path       log = fx.dir / "roll_test.log";
  Ptr<LogFile>   file(new LogFile(log.c_str(), nullptr, LOG_FILE_ASCII, 0));

  REQUIRE(file->open_file() == LogFile::LOG_FILE_NO_ERROR);

  char before[] = "before the roll\n";
  REQUIRE(LogFile::writeln(before, sizeof(before) - 1, file->get_fd(), log.c_str()) > 0);

  time_t start = at(1, 0, 0, 0);
  REQUIRE(file->roll(start, start + ONE_DAY, /* reopen_after_rolling */ true) == 1);

  char after[] = "after the roll\n";
  REQUIRE(LogFile::writeln(after, sizeof(after) - 1, file->get_fd(), log.c_str()) > 0);

  auto rolled = rolled_files(fx.dir);
  REQUIRE(rolled.size() == 1);
  CHECK(slurp(rolled[0]) == "before the roll\n");
  CHECK(slurp(log) == "after the roll\n");
}

TEST_CASE("a retired manager accepts no API objects", "[logging][api]")
{
  RollingFixture    fx("retired");
  auto              obj     = make_daily_object(fx, Log::NO_ROLLING);
  LogObjectManager &manager = fx.cfg->log_object_manager;

  ink_mutex_acquire(manager._APImutex);
  manager.retire();
  ink_mutex_release(manager._APImutex);

  CHECK(manager.manage_api_object(obj.get()) == LogObjectManager::MANAGER_RETIRED);
  CHECK_FALSE(manager.has_api_objects());
}

TEST_CASE("fast-buffered log reload replaces object on retention change and flushes safely", "[logging][rolling]")
{
  RollingFixture fx("fast_reload");
  auto           old_cfg = std::make_unique<LogConfig>();
  auto           new_cfg = std::make_unique<LogConfig>();
  // Exceed the normal config retirement delay to exercise pending per-thread buffers outliving old_cfg.
  old_cfg->max_secs_per_buffer = 3600;
  new_cfg->max_secs_per_buffer = 3600;
  Log::config                  = old_cfg.get();

  std::unique_ptr<LogFormat> fmt(MakeTextLogFormat("fast_retention"));
  REQUIRE(fmt->valid());

  // Use 2 flush threads so ~LogObject() must drain every flush queue, not just one slot.
  auto *old_obj = new LogObject(old_cfg.get(), fmt.get(), fx.dir.c_str(), "fast_retention", LOG_FILE_ASCII, nullptr,
                                Log::ROLL_ON_TIME_ONLY, 2, ONE_DAY, /* rolling_offset_hr */ 0, /* rolling_size_mb */ 0,
                                /* auto_created */ false, /* rolling_max_count */ 0, /* rolling_min_count */ 1,
                                /* reopen_after_rolling */ false, /* pipe_buffer_size */ 0, /* fast */ true);
  auto *new_obj = new LogObject(new_cfg.get(), fmt.get(), fx.dir.c_str(), "fast_retention", LOG_FILE_ASCII, nullptr,
                                Log::ROLL_ON_TIME_ONLY, 2, ONE_DAY, /* rolling_offset_hr */ 0, /* rolling_size_mb */ 0,
                                /* auto_created */ false, /* rolling_max_count */ 0, /* rolling_min_count */ 3,
                                /* reopen_after_rolling */ false, /* pipe_buffer_size */ 0, /* fast */ true);

  REQUIRE(old_cfg->log_object_manager.manage_object(old_obj) == LogObjectManager::NO_FILENAME_CONFLICTS);
  REQUIRE(new_cfg->log_object_manager.manage_object(new_obj) == LogObjectManager::NO_FILENAME_CONFLICTS);

  // Write a buffered entry into ThreadLocalLogBufferManager before the reload.
  REQUIRE(old_obj->log(nullptr, "entry-before-reload") == Log::LOG_OK);
  CHECK(old_obj->refcount() == 2); // old_cfg->log_object_manager + ThreadLocalLogBufferManager

  // Retention changed (min_count 1 -> 3), so transfer_objects() must keep new_obj instead of old_obj.
  new_cfg->log_object_manager.transfer_objects(old_cfg->log_object_manager);
  CHECK(new_cfg->log_object_manager.get_object_with_signature(new_obj->get_signature()) == new_obj);
  CHECK(new_cfg->log_object_manager.get_object_with_signature(new_obj->get_signature()) != old_obj);

  Log::config = new_cfg.get();

  // Log::change_configuration() flushes the old manager's objects after transfer_objects().
  // Fast-buffered objects have no shared m_log_buffer, so flush_all_objects() is a no-op on them.
  old_cfg->log_object_manager.flush_all_objects();
  old_obj->check_buffer_expiration(at(2, 0, 0, 1));

  // Retire old_cfg before the thread-local buffer expires: old_obj must stay alive while its buffer is pending.
  old_cfg.reset();
  CHECK(old_obj->refcount() == 1);

  // Also exercise the expired-only flush path using the same wall-clock basis as LogBuffer::expiration_time().
  auto expired_cfg                 = std::make_unique<LogConfig>();
  expired_cfg->max_secs_per_buffer = -1;
  Log::config                      = expired_cfg.get();
  auto *expired_obj = new LogObject(expired_cfg.get(), fmt.get(), fx.dir.c_str(), "fast_expired", LOG_FILE_ASCII, nullptr,
                                    Log::ROLL_ON_TIME_ONLY, 2, ONE_DAY, /* rolling_offset_hr */ 0, /* rolling_size_mb */ 0,
                                    /* auto_created */ false, /* rolling_max_count */ 0, /* rolling_min_count */ 1,
                                    /* reopen_after_rolling */ false, /* pipe_buffer_size */ 0, /* fast */ true);
  REQUIRE(expired_cfg->log_object_manager.manage_object(expired_obj) == LogObjectManager::NO_FILENAME_CONFLICTS);
  REQUIRE(expired_obj->log(nullptr, "expired-entry") == Log::LOG_OK);
  expired_cfg.reset();
  CHECK(expired_obj->refcount() == 1);

  // Set up a flush queue so ~LogObject() -> preproc_buffers() -> write_ascii_logbuffer3()
  // can enqueue the formatted LogFlushData without starting background flush threads.
  EventNotify   flush_notify;
  InkAtomicList flush_list;
  ink_atomiclist_init(&flush_list, "test_LogRolling flush list", 0);
  Log::flush_notify    = &flush_notify;
  Log::flush_data_list = &flush_list;

  auto drain_flushed = [&flush_list]() {
    std::string                                out;
    SLL<LogFlushData, LogFlushData::Link_link> q;
    q.head = static_cast<LogFlushData *>(ink_atomiclist_popall(&flush_list));
    while (LogFlushData *fdata = q.pop()) {
      if (fdata->m_data != nullptr && fdata->m_len > 0) {
        out.append(static_cast<const char *>(fdata->m_data), static_cast<size_t>(fdata->m_len));
      }
      delete fdata;
    }
    return out;
  };

  // Expired-only flush drains expired_obj while leaving the non-expired old_obj pending.
  LogObject::flush_thread_local_buffers(true);
  CHECK(old_obj->refcount() == 1);
  CHECK(drain_flushed().find("expired-entry") != std::string::npos);

  // Force-draining pending thread-local buffers hands the buffer to old_obj and releases its last reference,
  // flushing the buffered entry in ~LogObject().
  LogObject::flush_thread_local_buffers(false);
  CHECK(drain_flushed().find("entry-before-reload") != std::string::npos);

  Log::flush_notify    = nullptr;
  Log::flush_data_list = nullptr;
  Log::config          = fx.cfg.get();
}
