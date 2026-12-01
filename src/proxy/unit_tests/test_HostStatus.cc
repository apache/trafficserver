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

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include <unistd.h>

namespace
{
const std::string VALID_UP{"HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0"};
const std::string VALID_DOWN{"HOST_STATUS_DOWN,ACTIVE:DOWN:101:11,LOCAL:DOWN:102:12,MANUAL:DOWN:103:13,SELF_DETECT:DOWN:104"};

// A host status file that is removed when the test case ends.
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

  // A skipped host can still be managed.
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
