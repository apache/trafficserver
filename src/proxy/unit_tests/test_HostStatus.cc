/** @file

  Unit tests for host status records and their persistent store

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

#include "proxy/HostStatus.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>
#include <yaml-cpp/yaml.h>

namespace
{
const std::string VALID_UP{"HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0"};
const std::string VALID_DOWN{"HOST_STATUS_DOWN,ACTIVE:DOWN:101:11,LOCAL:DOWN:102:12,MANUAL:DOWN:103:13,SELF_DETECT:DOWN:104"};

class StoreFile
{
public:
  explicit StoreFile(std::string const &content)
  {
    std::string name = (std::filesystem::temp_directory_path() / "host_records_XXXXXX").string();
    int const   fd   = mkstemp(name.data());

    REQUIRE(0 <= fd);
    close(fd);
    _path = name;
    std::ofstream{_path} << content;
  }

  ~StoreFile()
  {
    std::error_code ec;
    std::filesystem::remove(_path, ec);
  }

  StoreFile(StoreFile const &)            = delete;
  StoreFile &operator=(StoreFile const &) = delete;

  std::string const &
  path() const
  {
    return _path;
  }

private:
  std::string _path;
};

std::string
serialize(HostStatRec &rec)
{
  std::stringstream ss;

  ss << rec;
  return ss.str();
}

constexpr auto SAVED       = HostStatus::SaveOutcome::DONE;  ///< Nothing further needs to be scheduled.
constexpr auto SAVE_AGAIN  = HostStatus::SaveOutcome::AGAIN; ///< A late change needs another save right away.
constexpr auto RETRY_LATER = HostStatus::SaveOutcome::RETRY; ///< The save failed and must be retried after a delay.

} // end anonymous namespace

TEST_CASE("HostStatRec round trips valid records", "[HostStatus]")
{
  auto const  text = GENERATE_COPY(VALID_UP, VALID_DOWN);
  std::string error;
  auto        rec = HostStatRec::parse(text, error);

  REQUIRE(rec.has_value());
  CHECK(error.empty());
  CHECK(serialize(*rec) == text);

  std::stringstream ss;
  rec->operator<<(ss);
  CHECK(ss.str() == text);
}

TEST_CASE("HostStatRec parses every field", "[HostStatus]")
{
  std::string error;
  auto        rec = HostStatRec::parse(VALID_DOWN, error);

  REQUIRE(rec.has_value());
  CHECK(rec->status == TS_HOST_STATUS_DOWN);
  CHECK(rec->reasons == Reason::ALL);
  CHECK(rec->active_marked_down == 101);
  CHECK(rec->active_down_time == 11);
  CHECK(rec->local_marked_down == 102);
  CHECK(rec->local_down_time == 12);
  CHECK(rec->manual_marked_down == 103);
  CHECK(rec->manual_down_time == 13);
  CHECK(rec->self_detect_marked_down == 104);
}

TEST_CASE("HostStatRec rejects malformed records", "[HostStatus]")
{
  auto const text =
    GENERATE(as<std::string>{},
             // Status.
             "", ",", "garbage", "HOST_STATUS_UP ", "HOST_STATUS_INIT,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_INVALID,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             // Field count.
             "HOST_STATUS_UP", "HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0,",
             // Reasons.
             "HOST_STATUS_UP,ACTIVE:UP:0:0,ACTIVE:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,OTHER:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:MAYBE:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             // Value count.
             "HOST_STATUS_UP,ACTIVE,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0:0",
             // Numbers.
             "HOST_STATUS_UP,ACTIVE:UP::0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:1x:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:-1:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:-1,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:99999999999999999999,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0",
             "HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:99999999999999999999");

  std::string error;

  CAPTURE(text);
  CHECK_FALSE(HostStatRec::parse(text, error).has_value());
  CHECK_FALSE(error.empty());
}

TEST_CASE("HostStatRec requires a reason for a down status", "[HostStatus]")
{
  std::string error;

  SECTION("no reason")
  {
    // A time without a reason is not enough.
    auto const marked_down = GENERATE(as<std::string>{}, "0", "101");
    auto const text        = "HOST_STATUS_DOWN,ACTIVE:UP:" + marked_down + ":0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0";

    CAPTURE(text);
    CHECK_FALSE(HostStatRec::parse(text, error).has_value());
    CHECK(error.starts_with("down without a reason"));
  }
  SECTION("any single reason")
  {
    auto const  reason = GENERATE(Reason::ACTIVE, Reason::LOCAL, Reason::MANUAL, Reason::SELF_DETECT);
    HostStatRec original;

    original.status  = TS_HOST_STATUS_DOWN;
    original.reasons = reason;

    auto const text = serialize(original);
    auto const rec  = HostStatRec::parse(text, error);

    CAPTURE(text, error);
    REQUIRE(rec.has_value());
    CHECK(rec->status == TS_HOST_STATUS_DOWN);
    CHECK(rec->reasons == reason);
  }
}

TEST_CASE("HostStatRec rejects an up status with a down reason", "[HostStatus]")
{
  auto const  reason = GENERATE(Reason::ACTIVE, Reason::LOCAL, Reason::MANUAL, Reason::SELF_DETECT);
  HostStatRec original;
  std::string error;

  original.status  = TS_HOST_STATUS_UP;
  original.reasons = reason;

  auto const text = serialize(original);

  CAPTURE(text);
  CHECK_FALSE(HostStatRec::parse(text, error).has_value());
  CHECK(error.starts_with("up with a down reason"));
}

TEST_CASE("A down reason loaded with an up status does not keep a recovered host down", "[HostStatus]")
{
  StoreFile   store{"statuses:\n"
                    "  - hostname: load-up-reason.test\n"
                    "    status: HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:DOWN:0:0,SELF_DETECT:UP:0\n"};
  HostStatus &hs = HostStatus::instance();

  hs.loadFromFile(store.path());
  CHECK(hs.getHostStatus("load-up-reason.test") == nullptr);

  hs.setHostStatus("load-up-reason.test", TS_HOST_STATUS_DOWN, 0, Reason::ACTIVE);
  hs.setHostStatus("load-up-reason.test", TS_HOST_STATUS_UP, 0, Reason::ACTIVE);

  auto *rec = hs.getHostStatus("load-up-reason.test");
  REQUIRE(rec != nullptr);
  CHECK(rec->status == TS_HOST_STATUS_UP);
  CHECK(rec->reasons == 0);
}

TEST_CASE("Only expired reasons are cleared by a lookup", "[HostStatus]")
{
  StoreFile   store{"statuses:\n"
                    "  - hostname: expire-all.test\n"
                    "    status: HOST_STATUS_DOWN,ACTIVE:DOWN:101:11,LOCAL:DOWN:102:12,MANUAL:DOWN:103:13,SELF_DETECT:UP:0\n"
                    "  - hostname: expire-some.test\n"
                    "    status: HOST_STATUS_DOWN,ACTIVE:DOWN:101:11,LOCAL:DOWN:102:12,MANUAL:DOWN:103:0,SELF_DETECT:UP:0\n"};
  HostStatus &hs = HostStatus::instance();

  hs.loadFromFile(store.path());

  auto *all = hs.getHostStatus("expire-all.test");
  REQUIRE(all != nullptr);
  CHECK(all->status == TS_HOST_STATUS_UP);
  CHECK(all->reasons == 0);

  // A down time of 0 never expires.
  auto *some = hs.getHostStatus("expire-some.test");
  REQUIRE(some != nullptr);
  CHECK(some->status == TS_HOST_STATUS_DOWN);
  CHECK(some->reasons == Reason::MANUAL);
}

TEST_CASE("A lookup does not expire a reason marked down at the largest time", "[HostStatus]")
{
  auto const  max = std::to_string(std::numeric_limits<time_t>::max());
  StoreFile   store{"statuses:\n"
                    "  - hostname: expire-max.test\n"
                    "    status: HOST_STATUS_DOWN,ACTIVE:DOWN:" +
                  max + ":1,LOCAL:DOWN:" + max + ":1,MANUAL:DOWN:" + max + ":1,SELF_DETECT:UP:0\n"};
  HostStatus &hs = HostStatus::instance();

  hs.loadFromFile(store.path());

  auto *rec = hs.getHostStatus("expire-max.test");
  REQUIRE(rec != nullptr);
  CHECK(rec->status == TS_HOST_STATUS_DOWN);
  CHECK(rec->reasons == (Reason::ACTIVE | Reason::LOCAL | Reason::MANUAL));
}

TEST_CASE("Non-operational statuses serialize explicitly and are not restorable", "[HostStatus]")
{
  HostStatRec rec;
  std::string expected;

  SECTION("INIT")
  {
    rec.status = TS_HOST_STATUS_INIT;
    expected   = "HOST_STATUS_INIT,";
  }
  SECTION("outside the name table")
  {
    rec.status = static_cast<TSHostStatus>(3);
    expected   = "HOST_STATUS_INVALID,";
  }

  auto const  text = serialize(rec);
  std::string error;

  CHECK(text.starts_with(expected));
  CHECK(text.ends_with("SELF_DETECT:UP:0"));
  CHECK_FALSE(HostStatRec::parse(text, error).has_value());
}

TEST_CASE("A malformed entry does not affect other entries", "[HostStatus]")
{
  StoreFile   store{"statuses:\n"
                    "  - hostname: load-first.test\n"
                    "    status: " +
                  VALID_DOWN +
                  "\n"
                    "  - hostname: load-empty.test\n"
                    "    status: \"\"\n"
                    "  - hostname: load-truncated.test\n"
                    "    status: HOST_STATUS_DOWN,ACTIVE:DOWN\n"
                    "  - hostname: load-no-reason.test\n"
                    "    status: HOST_STATUS_DOWN,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0\n"
                    "  - hostname: load-null.test\n"
                    "    status:\n"
                    "  - hostname: load-missing.test\n"
                    "  - hostname: load-sequence.test\n"
                    "    status: [a, b]\n"
                    "  - hostname: [a, b]\n"
                    "    status: " +
                  VALID_UP +
                  "\n"
                    "  - hostname: \"\"\n"
                    "    status: " +
                  VALID_UP +
                  "\n"
                    "  - scalar\n"
                    "  -\n"
                    "  - hostname: load-last.test\n"
                    "    status: " +
                  VALID_UP + "\n"};
  HostStatus &hs = HostStatus::instance();

  hs.loadFromFile(store.path());

  auto *first = hs.getHostStatus("load-first.test");
  REQUIRE(first != nullptr);
  // Self detection has no duration, so the record stays down after the other reasons expire.
  CHECK((first->reasons & Reason::SELF_DETECT) != 0);
  CHECK(first->status == TS_HOST_STATUS_DOWN);

  auto *last = hs.getHostStatus("load-last.test");
  REQUIRE(last != nullptr);
  CHECK(last->status == TS_HOST_STATUS_UP);

  for (auto const *name : {"load-empty.test", "load-truncated.test", "load-no-reason.test", "load-null.test", "load-missing.test",
                           "load-sequence.test", ""}) {
    CAPTURE(name);
    CHECK(hs.getHostStatus(name) == nullptr);
  }

  hs.setHostStatus("load-empty.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  auto *skipped = hs.getHostStatus("load-empty.test");
  REQUIRE(skipped != nullptr);
  CHECK(skipped->status == TS_HOST_STATUS_DOWN);
}

TEST_CASE("A file without a usable status list is tolerated", "[HostStatus]")
{
  auto const content = GENERATE(as<std::string>{}, "", "scalar\n", "[]\n", "other: 1\n", "statuses:\n", "statuses: text\n",
                                "statuses: {a: b}\n", "statuses: [\n");
  StoreFile  store{content};

  CAPTURE(content);
  CHECK_NOTHROW(HostStatus::instance().loadFromFile(store.path()));
}

TEST_CASE("Unsupported statuses cannot be set", "[HostStatus]")
{
  HostStatus &hs  = HostStatus::instance();
  auto const  bad = GENERATE(TS_HOST_STATUS_INIT, static_cast<TSHostStatus>(3));

  hs.setHostStatus("set-unknown.test", bad, 0, Reason::MANUAL);
  CHECK(hs.getHostStatus("set-unknown.test") == nullptr);

  hs.setHostStatus("set-known.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  auto *rec = hs.getHostStatus("set-known.test");
  REQUIRE(rec != nullptr);
  auto const before = serialize(*rec);

  hs.setHostStatus("set-known.test", bad, 10, Reason::ALL);
  CHECK(serialize(*rec) == before);
}

TEST_CASE("An update without a known reason applies to the manual reason", "[HostStatus]")
{
  HostStatus  &hs        = HostStatus::instance();
  unsigned int requested = GENERATE(0u, 0x10u);
  std::string  host      = "no-reason-" + std::to_string(requested) + ".test";

  hs.setHostStatus(host, TS_HOST_STATUS_DOWN, 0, requested);
  auto *rec = hs.getHostStatus(host);
  REQUIRE(rec != nullptr);
  CHECK(rec->status == TS_HOST_STATUS_DOWN);
  CHECK(rec->reasons == Reason::MANUAL);

  std::string error;
  auto const  restored = HostStatRec::parse(serialize(*rec), error);
  CAPTURE(error);
  REQUIRE(restored.has_value());
  CHECK(restored->status == TS_HOST_STATUS_DOWN);

  hs.setHostStatus(host, TS_HOST_STATUS_UP, 0, requested);
  CHECK(rec->status == TS_HOST_STATUS_UP);
  CHECK(rec->reasons == 0);

  std::string const active = "no-reason-active-" + std::to_string(requested) + ".test";
  hs.setHostStatus(active, TS_HOST_STATUS_DOWN, 0, Reason::ACTIVE);
  hs.setHostStatus(active, TS_HOST_STATUS_UP, 0, requested);
  rec = hs.getHostStatus(active);
  REQUIRE(rec != nullptr);
  CHECK(rec->status == TS_HOST_STATUS_DOWN);
  CHECK(rec->reasons == Reason::ACTIVE);
}

TEST_CASE("Only an explicit down status makes a host ineligible", "[HostStatus]")
{
  HostStatRec rec;

  CHECK(effective_host_status(nullptr) == TS_HOST_STATUS_UP);
  for (auto const status : {TS_HOST_STATUS_INIT, TS_HOST_STATUS_UP, static_cast<TSHostStatus>(3)}) {
    rec.status = status;
    CHECK(effective_host_status(&rec) == TS_HOST_STATUS_UP);
  }
  rec.status = TS_HOST_STATUS_DOWN;
  CHECK(effective_host_status(&rec) == TS_HOST_STATUS_DOWN);
}

TEST_CASE("A save replaces the whole file", "[HostStatus]")
{
  StoreFile   store{std::string(1 << 20, '#')};
  HostStatus &hs = HostStatus::instance();

  hs.setHostStatus("save-down.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  REQUIRE(hs.saveToFile(store.path()));
  CHECK_FALSE(std::filesystem::exists(store.path() + ".tmp"));

  bool       found   = false;
  auto const records = YAML::LoadFile(store.path());
  for (auto const &entry : records["statuses"]) {
    std::string error;
    auto const  rec = HostStatRec::parse(entry["status"].as<std::string>(), error);

    CAPTURE(error);
    REQUIRE(rec.has_value());
    if (entry["hostname"].as<std::string>() == "save-down.test") {
      found = true;
      CHECK(rec->status == TS_HOST_STATUS_DOWN);
      CHECK(rec->reasons == Reason::MANUAL);
    }
  }
  CHECK(found);
}

TEST_CASE("A failed save preserves the existing file", "[HostStatus]")
{
  std::string const original{"statuses:\n  []\n"};
  StoreFile         store{original};
  StoreFile         blocker{""};
  HostStatus       &hs = HostStatus::instance();

  SECTION("the temporary file cannot be opened")
  {
    std::string const tmp_path = store.path() + ".tmp";

    REQUIRE(std::filesystem::create_directory(tmp_path));
    CHECK_FALSE(hs.saveToFile(store.path()));
    std::filesystem::remove(tmp_path);

    std::ifstream in{store.path()};
    CHECK(std::string(std::istreambuf_iterator<char>{in}, {}) == original);
  }
  SECTION("the temporary file cannot be renamed")
  {
    std::filesystem::remove(blocker.path());
    REQUIRE(std::filesystem::create_directory(blocker.path()));
    CHECK_FALSE(hs.saveToFile(blocker.path()));
    CHECK(std::filesystem::is_directory(blocker.path()));
    CHECK_FALSE(std::filesystem::exists(blocker.path() + ".tmp"));
  }
}

TEST_CASE("Concurrent saves never expose a partial file", "[HostStatus]")
{
  constexpr int HOSTS = 200;
  constexpr int SAVES = 25;

  HostStatus &hs = HostStatus::instance();
  for (int i = 0; i < HOSTS; ++i) {
    hs.setHostStatus("concurrent-" + std::to_string(i) + ".test", TS_HOST_STATUS_UP, 0, Reason::MANUAL);
  }

  StoreFile store{""};
  REQUIRE(hs.saveToFile(store.path()));
  auto const expected = YAML::LoadFile(store.path())["statuses"].size();

  std::atomic<int>         active{2};
  std::atomic<int>         failures{0};
  std::vector<std::thread> writers;
  for (int t = 0; t < 2; ++t) {
    writers.emplace_back([&, t] {
      for (int i = 0; i < SAVES; ++i) {
        // Status changes vary the length of the file.
        hs.setHostStatus("concurrent-" + std::to_string(t) + ".test", i % 2 ? TS_HOST_STATUS_UP : TS_HOST_STATUS_DOWN, 0,
                         Reason::MANUAL);
        if (!hs.saveToFile(store.path())) {
          ++failures;
        }
      }
      --active;
    });
  }

  // Assertions wait until the writers are joined, as a failure would otherwise destroy joinable threads.
  int bad_reads = 0;
  do {
    try {
      auto const  records = YAML::LoadFile(store.path());
      std::string error;

      if (records["statuses"].size() != expected) {
        ++bad_reads;
      }
      for (auto const &entry : records["statuses"]) {
        if (!HostStatRec::parse(entry["status"].as<std::string>(), error)) {
          ++bad_reads;
        }
      }
    } catch (std::exception const &) {
      ++bad_reads;
    }
  } while (0 < active);

  for (auto &writer : writers) {
    writer.join();
  }
  CHECK(failures == 0);
  CHECK(bad_reads == 0);
  CHECK(YAML::LoadFile(store.path())["statuses"].size() == expected);
}

TEST_CASE("Saves are coalesced while one is outstanding", "[HostStatus]")
{
  StoreFile   store{""};
  HostStatus &hs = HostStatus::instance();

  REQUIRE(hs.markSaveNeeded());
  CHECK_FALSE(hs.markSaveNeeded());
  hs.setHostStatus("coalesced.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  CHECK_FALSE(hs.markSaveNeeded());

  CHECK(hs.savePending(store.path()) == SAVED);
  bool found = false;
  for (auto const &entry : YAML::LoadFile(store.path())["statuses"]) {
    found = found || entry["hostname"].as<std::string>() == "coalesced.test";
  }
  CHECK(found);

  CHECK(hs.markSaveNeeded());
  CHECK(hs.savePending(store.path()) == SAVED);
}

TEST_CASE("A failed save is retried until it succeeds", "[HostStatus]")
{
  StoreFile   store{""};
  StoreFile   blocker{""};
  HostStatus &hs = HostStatus::instance();

  // A directory in place of the file makes the rename fail.
  std::filesystem::remove(blocker.path());
  REQUIRE(std::filesystem::create_directory(blocker.path()));

  hs.setHostStatus("retried.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  REQUIRE(hs.markSaveNeeded());
  CHECK(hs.savePending(blocker.path()) == RETRY_LATER);

  // The retry is still scheduled, so it must cover this change without another save being scheduled.
  hs.setHostStatus("after-failure.test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
  CHECK_FALSE(hs.markSaveNeeded());

  CHECK(hs.savePending(store.path()) == SAVED);
  bool found_retried       = false;
  bool found_after_failure = false;
  for (auto const &entry : YAML::LoadFile(store.path())["statuses"]) {
    auto const hostname = entry["hostname"].as<std::string>();

    found_retried       = found_retried || hostname == "retried.test";
    found_after_failure = found_after_failure || hostname == "after-failure.test";
  }
  CHECK(found_retried);
  CHECK(found_after_failure);

  // The successful retry releases the schedule for the next change.
  CHECK(hs.markSaveNeeded());
  CHECK(hs.savePending(store.path()) == SAVED);
}

TEST_CASE("Coalesced saves include every change", "[HostStatus]")
{
  constexpr int CHANGES = 200;

  StoreFile   store{""};
  HostStatus &hs = HostStatus::instance();

  // Stands in for the event system: each queued entry is one scheduled call to savePending().
  std::atomic<int>  queued{0};
  std::atomic<int>  overlaps{0};
  std::atomic<bool> done{false};
  std::thread       changer([&] {
    for (int i = 0; i < CHANGES; ++i) {
      hs.setHostStatus("coalesce-" + std::to_string(i) + ".test", TS_HOST_STATUS_DOWN, 0, Reason::MANUAL);
      if (hs.markSaveNeeded() && 1 < ++queued) {
        ++overlaps;
      }
    }
    done = true;
  });

  while (!done || 0 < queued) {
    if (0 < queued) {
      --queued;
      if (hs.savePending(store.path()) == SAVE_AGAIN && 1 < ++queued) {
        ++overlaps;
      }
    } else {
      std::this_thread::yield();
    }
  }
  changer.join();

  CHECK(overlaps == 0);
  int saved = 0;
  for (auto const &entry : YAML::LoadFile(store.path())["statuses"]) {
    std::string error;

    if (entry["hostname"].as<std::string>().starts_with("coalesce-")) {
      auto const rec = HostStatRec::parse(entry["status"].as<std::string>(), error);
      if (rec && rec->status == TS_HOST_STATUS_DOWN) {
        ++saved;
      }
    }
  }
  CHECK(saved == CHANGES);
}
