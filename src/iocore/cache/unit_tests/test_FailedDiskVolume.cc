/** @file

  Tests which stripes objects go to once a disk fails, if their volumes are chosen by a remap rule or are the default ones.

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
#include "../P_CacheHosting.h"
#include "tscore/Layout.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

extern std::vector<std::unique_ptr<CacheDisk>> gdisks;
extern int                                     gndisks;

namespace
{
constexpr int N_KEYS = 2000;

/// The spans, in the order that they are configured. The first volume has all but the last.
constexpr char const *SPANS[] = {"first", "second", "other"};

enum class ChosenBy { REMAP_RULE, DEFAULT_VOLUMES };

/// @return The names of the spans that objects go to if the first volume is chosen for them.
std::set<std::string>
spans_used(CacheHostRecord *volume, ChosenBy chosen_by)
{
  std::set<std::string> spans;
  default_volumes_host_rec = chosen_by == ChosenBy::DEFAULT_VOLUMES ? volume : nullptr;
  for (uint64_t i = 0; i < N_KEYS; ++i) {
    CacheKey key;
    CryptoContext().hash_immediate(key, &i, sizeof(i));
    auto const *stripe = theCache->key_to_stripe(&key, "www.example.com", chosen_by == ChosenBy::REMAP_RULE ? volume : nullptr);
    spans.insert(std::filesystem::path(stripe->disk->path).parent_path().filename().string());
  }
  default_volumes_host_rec = nullptr;
  return spans;
}

class FailDisks : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */) override
  {
    char                             error[256];
    std::unique_ptr<CacheHostRecord> volume{createCacheHostRecord("1", error, sizeof(error))};
    REQUIRE(volume != nullptr);
    REQUIRE(gndisks == 3);

    _check(volume.get(), {"first", "second"});
    _fail("first");
    // The volume keeps its objects as long as it has a disk.
    _check(volume.get(), {"second"});
    _fail("second");
    _check(volume.get(), {"other"});

    TEST_DONE();
    delete this;
    return 0;
  }

private:
  static void
  _check(CacheHostRecord *volume, std::set<std::string> const &expected)
  {
    for (ChosenBy chosen_by : {ChosenBy::REMAP_RULE, ChosenBy::DEFAULT_VOLUMES}) {
      CAPTURE(chosen_by == ChosenBy::REMAP_RULE);
      CHECK(spans_used(volume, chosen_by) == expected);
    }
  }

  static void
  _fail(std::string const &span)
  {
    for (auto const &disk : gdisks) {
      if (std::filesystem::path(disk->path).parent_path().filename() == span) {
        cacheProcessor.mark_storage_offline(disk.get());
        return;
      }
    }
    FAIL("there is no span " << span);
  }
};
} // end anonymous namespace

TEST_CASE("Objects of a chosen volume do not go to a failed disk", "[cache][volume]")
{
  auto const dir = std::filesystem::temp_directory_path() / ("test_FailedDiskVolume." + std::to_string(getpid()));
  std::filesystem::create_directory(dir);
  {
    std::ofstream config(dir / "storage.yaml");
    config << "cache:\n  spans:\n";
    for (char const *span : SPANS) {
      std::filesystem::create_directory(dir / span);
      config << "    - {name: " << span << ", path: " << (dir / span).string() << ", size: 256M}\n";
    }
    config << "  volumes:\n"
              "    - {id: 1, spans: [{use: first, size: 100%}, {use: second, size: 100%}]}\n"
              "    - {id: 2, spans: [{use: other, size: 100%}]}\n";
  }
  Layout::get()->sysconfdir = dir.string();

  init_cache(0);
  this_ethread()->schedule_imm(new FailDisks);
  this_thread()->execute();
  std::filesystem::remove_all(dir);
}
