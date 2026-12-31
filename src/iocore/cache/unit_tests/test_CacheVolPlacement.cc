/** @file

  Test where cplist_reconfigure() puts a volume when the cache has two disks.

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
#include "../Stripe.h"

#include "tscore/Layout.h"

#include <string>
#include <utility>

// Required by main.h
int  cache_vols           = 2;
bool reuse_existing_cache = false;

extern int                                     gndisks;
extern std::vector<std::unique_ptr<CacheDisk>> gdisks;
extern Queue<CacheVol>                         cp_list;
extern int                                     cp_list_len;
extern ConfigVolumes                           config_volumes;

extern void cplist_init();
extern int  cplist_reconfigure();

namespace
{
void
delete_cache_vols()
{
  while (CacheVol *cp = cp_list.dequeue()) {
    for (int disk = 0; disk < gndisks; ++disk) {
      if (cp->disk_stripes[disk] != nullptr) {
        cp->disk_stripes[disk]->disk->delete_volume(cp->vol_number);
      }
    }
    ats_free(cp->disk_stripes);
    ats_free(cp->stripes);
    delete cp;
  }
  cp_list_len = 0;
}

class CacheVolPlacementTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(gndisks == 2);

    delete_cache_vols();
    ConfigVolumes saved_config_volumes = std::move(config_volumes);
    int const     saved_gnstripes      = gnstripes;

    // One volume of one stripe goes on one disk. Each call must start at the first disk. If a call started where the
    // previous call stopped, the second call would put the volume on the second disk.
    for (int call = 0; call < 2; ++call) {
      CAPTURE(call);

      ConfigVol *config_vol           = new ConfigVol();
      config_vol->number              = 1;
      config_vol->scheme              = CacheType::HTTP;
      config_vol->size.absolute_value = 128;
      config_vol->size.in_percent     = false;
      config_vol->cachep              = nullptr;
      config_volumes.cp_queue.enqueue(config_vol);
      config_volumes.num_volumes++;

      cplist_init();
      REQUIRE(cplist_reconfigure() == 0);
      REQUIRE(cp_list.head != nullptr);
      CHECK(cp_list.head->disk_stripes[0] != nullptr);
      CHECK(cp_list.head->disk_stripes[1] == nullptr);

      delete_cache_vols();
      config_volumes.clear_all();
    }

    config_volumes = std::move(saved_config_volumes);
    gnstripes      = saved_gnstripes;

    test_done();
    delete this;

    return 0;
  }
};
} // end anonymous namespace

TEST_CASE("cplist_reconfigure() starts each call at the first disk")
{
  // The storage file of this test has two disks.
  Layout::get()->sysconfdir = std::string(TS_ABS_TOP_SRCDIR) + "/src/iocore/cache/unit_tests/etc/two_disks/";

  init_cache(0);

  CacheVolPlacementTest *init = new CacheVolPlacementTest;

  this_ethread()->schedule_imm(init);
  this_thread()->execute();
}
