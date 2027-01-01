/** @file

  Unit tests for the scan that preserves pinned documents, on stripes of every size.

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
#include "test_doubles.h"

#include "../P_CacheDir.h"
#include "../P_CacheInternal.h"
#include "../PreservationTable.h"

#include <cstdint>
#include <cstring>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr bool PRESERVED = true;  ///< The scan marks the document for evacuation.
constexpr bool LEFT      = false; ///< The scan leaves the document alone.

constexpr bool THIS_CYCLE = true;  ///< Written since the write position last wrapped.
constexpr bool LAST_CYCLE = false; ///< Written before that, so the write position is heading for it.

constexpr off_t GB = off_t{1} << 30;
constexpr off_t TB = off_t{1} << 40;

struct PinScanCase {
  char const *description;   ///< What the case exercises.
  off_t       stripe_size;   ///< In bytes.
  off_t       write_pos;     ///< In bytes, from the start of the data.
  off_t       doc_pos;       ///< Where the pinned document is, in bytes from the start of the data.
  bool        is_this_cycle; ///< When the document was written.
  bool        is_preserved;  ///< Whether the scan should mark it.
};

/** Turns pinning on for a scope. */
class PermitPinning
{
public:
  PermitPinning() : _saved(cache_config_permit_pinning) { cache_config_permit_pinning = 1; }
  ~PermitPinning() { cache_config_permit_pinning = _saved; }

private:
  int _saved;
};
} // namespace

// The scan covers the next sixteenth of the stripe, and a little more, from the write position.
TEST_CASE("The pin scan preserves the pinned documents in the way of the write position")
{
  auto const test = GENERATE(values<PinScanCase>({
    {"ahead, small stripe",                  16 * GB,   1 * GB,            1 * GB + GB / 2,   LAST_CYCLE, PRESERVED},
    {"too far ahead, small stripe",          16 * GB,   1 * GB,            4 * GB,            LAST_CYCLE, LEFT     },
    {"behind, small stripe",                 16 * GB,   8 * GB,            1 * GB,            THIS_CYCLE, LEFT     },
    {"past the wrap, small stripe",          16 * GB,   15 * GB + GB / 2,  GB / 4,            THIS_CYCLE, PRESERVED},
    {"beyond the wrap window, small stripe", 16 * GB,   15 * GB + GB / 2,  4 * GB,            THIS_CYCLE, LEFT     },
    {"scan crosses 1 TB, document before",   3 * TB,    1 * TB - 10 * GB,  1 * TB - 5 * GB,   LAST_CYCLE, PRESERVED},
    {"scan crosses 1 TB, document after",    3 * TB,    1 * TB - 10 * GB,  1 * TB + 5 * GB,   LAST_CYCLE, PRESERVED},
    {"scan is above 1 TB",                   3 * TB,    1 * TB + 100 * GB, 1 * TB + 110 * GB, LAST_CYCLE, PRESERVED},
    {"scan is above 2 TB",                   3 * TB,    2 * TB + 100 * GB, 2 * TB + 110 * GB, LAST_CYCLE, PRESERVED},
    {"2 TB past the scan",                   3 * TB,    100 * GB,          2 * TB + 110 * GB, LAST_CYCLE, LEFT     },
    {"behind, stripe over 1 TB",             1536 * GB, 500 * GB,          100 * GB,          THIS_CYCLE, LEFT     },
    {"past the wrap, stripe over 1 TB",      1536 * GB, 1530 * GB,         10 * GB,           THIS_CYCLE, PRESERVED},
    {"beyond the wrap window, over 1 TB",    1536 * GB, 1530 * GB,         500 * GB,          THIS_CYCLE, LEFT     },
  }));
  CAPTURE(test.description, test.stripe_size, test.write_pos, test.doc_pos, test.is_this_cycle);

  // An average object size this large keeps the directory of a huge stripe small. No disk space is used.
  constexpr int AVG_OBJ_SIZE = 64 << 20;
  PermitPinning permit;
  CacheDisk     disk;
  init_disk(disk);
  StripeSM stripe{&disk, test.stripe_size / STORE_BLOCK_SIZE, 0, AVG_OBJ_SIZE};
  memset(stripe.directory.raw_dir, 0, stripe.directory.raw_dir_size);
  stripe.directory.header->phase     = 1;
  stripe.directory.header->write_pos = stripe.start + test.write_pos;
  stripe.scan_pos                    = stripe.start;

  Dir *dir = stripe.directory.get_entry(stripe.directory.entries() - DIR_DEPTH);
  dir_set_offset(dir, stripe.offset_to_vol_offset(stripe.start + test.doc_pos));
  dir_set_phase(dir, test.is_this_cycle ? 1 : 0);
  dir_set_head(dir, 1);
  dir_set_pinned(dir, 1);

  stripe.get_preserved_dirs().periodic_scan(&stripe);

  EvacuationBlock const *block = stripe.get_preserved_dirs().find(*dir);
  CHECK((block != nullptr) == test.is_preserved);
}

TEST_CASE("A directory can have more entries than an int holds")
{
  Directory directory;
  directory.segments = 40000;
  directory.buckets  = 16384;
  CHECK(directory.entries() == int64_t{40000} * 16384 * DIR_DEPTH);
}
