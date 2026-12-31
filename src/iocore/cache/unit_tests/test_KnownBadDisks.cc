/** @file

  Tests that disks that failed are remembered over a restart, in a place that the server can write to.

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

#include "main.h"
#include "tscore/Filenames.h"
#include "tscore/Layout.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

extern std::vector<std::unique_ptr<CacheDisk>> gdisks;
extern int                                     gndisks;

namespace
{
constexpr bool IS_ADMIN = true; ///< The disk goes from online to offline, without the errors that make it a failing one.

/// @return The paths in a list of bad disks.
std::set<std::string>
read_list(std::filesystem::path const &path)
{
  std::set<std::string> disks;
  std::ifstream         list{path};
  for (std::string line; std::getline(list, line);) {
    disks.insert(line);
  }
  return disks;
}

/// Checks that one of three disks is left out, and has another fail.
class FailDisk : public CacheInit
{
public:
  explicit FailDisk(std::filesystem::path dir) : _dir(std::move(dir)) {}

  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */) override
  {
    std::string const known = _disk("known"), failing = _disk("failing");
    REQUIRE(gndisks == 2);
    CHECK(gdisks[0]->path == failing);
    CHECK(gdisks[1]->path == _disk("good"));

    // Each span is in one of the counts, also if it was left out.
    CHECK(ts::Metrics::Gauge::load(cache_rsb.span_offline) == 1);
    CHECK(ts::Metrics::Gauge::load(cache_rsb.span_online) == 2);

    cacheProcessor.mark_storage_offline(gdisks[0].get(), IS_ADMIN);
    CHECK(ts::Metrics::Gauge::load(cache_rsb.span_offline) == 2);
    CHECK(ts::Metrics::Gauge::load(cache_rsb.span_online) == 1);
    CHECK(read_list(_dir / "cache" / ts::filename::BAD_DISKS) == std::set{known, failing});

    TEST_DONE();
    delete this;
    return 0;
  }

private:
  std::string
  _disk(char const *name) const
  {
    return (_dir / name / "cache.db").string();
  }

  std::filesystem::path _dir;
};
} // end anonymous namespace

TEST_CASE("Disks that failed are remembered in the cache directory", "[cache][disk]")
{
  auto const dir = std::filesystem::temp_directory_path() / ("test_KnownBadDisks." + std::to_string(getpid()));
  std::filesystem::create_directories(dir / "cache");
  {
    std::ofstream config{dir / "storage.yaml"};
    config << "cache:\n  spans:\n";
    for (char const *name : {"known", "failing", "good"}) {
      std::filesystem::create_directory(dir / name);
      config << "    - {name: " << name << ", path: " << (dir / name).string() << ", size: 256M}\n";
    }
    std::ofstream list{dir / "cache" / ts::filename::BAD_DISKS};
    list << (dir / "known" / "cache.db").string() << "\n";
  }
  // An installation lets the server write to the cache directory, but not to the one for all local state.
  Layout::get()->sysconfdir    = dir.string();
  Layout::get()->localstatedir = (dir / "storage.yaml" / "not_a_directory").string();
  Layout::get()->cachedir      = (dir / "cache").string();
  REQUIRE(RecSetRecordInt("proxy.config.cache.persist_bad_disks", 1, REC_SOURCE_EXPLICIT) == REC_ERR_OKAY);

  init_cache(0);
  this_ethread()->schedule_imm(new FailDisk{dir});
  this_thread()->execute();
  std::filesystem::remove_all(dir);
}
