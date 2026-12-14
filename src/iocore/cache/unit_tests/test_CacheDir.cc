/** @file

  A brief file description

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

#include "iocore/eventsystem/Event.h"
#include "main.h"

#include "../P_CacheDir.h"
#include "../P_CacheInternal.h"

#include "tscore/Random.h"

#include <type_traits>
#include <utility>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
static_assert(std::is_same_v<decltype(dir_in_seg(std::declval<const Dir *>(), 0)), const Dir *>);
static_assert(std::is_same_v<decltype(dir_from_offset(0, std::declval<const Dir *>())), const Dir *>);
static_assert(std::is_same_v<decltype(next_dir(std::declval<const Dir *>(), std::declval<const Dir *>())), const Dir *>);
static_assert(std::is_same_v<decltype(dir_bucket(0, std::declval<const Dir *>())), const Dir *>);
static_assert(std::is_same_v<decltype(dir_bucket_row(std::declval<const Dir *>(), 0)), const Dir *>);
static_assert(std::is_same_v<decltype(std::declval<const Directory &>().get_segment(0)), const Dir *>);
static_assert(std::is_same_v<decltype(std::declval<const Directory &>().get_entry(0)), const Dir *>);

static_assert(std::is_same_v<decltype(dir_in_seg(std::declval<Dir *>(), 0)), Dir *>);
static_assert(std::is_same_v<decltype(dir_from_offset(0, std::declval<Dir *>())), Dir *>);
static_assert(std::is_same_v<decltype(next_dir(std::declval<Dir *>(), std::declval<Dir *>())), Dir *>);
static_assert(std::is_same_v<decltype(dir_bucket(0, std::declval<Dir *>())), Dir *>);
static_assert(std::is_same_v<decltype(dir_bucket_row(std::declval<Dir *>(), 0)), Dir *>);
static_assert(std::is_same_v<decltype(std::declval<Directory &>().get_segment(0)), Dir *>);
static_assert(std::is_same_v<decltype(std::declval<Directory &>().get_entry(0)), Dir *>);

// insert(), overwrite() and remove() only read the entries they are handed.
static_assert(std::is_same_v<decltype(std::declval<Directory &>().insert(nullptr, nullptr, std::declval<const Dir *>())), int>);
static_assert(std::is_same_v<decltype(std::declval<Directory &>().overwrite(nullptr, nullptr, std::declval<const Dir *>(),
                                                                            std::declval<const Dir *>())),
                             int>);
static_assert(std::is_same_v<decltype(std::declval<Directory &>().remove(nullptr, nullptr, std::declval<const Dir *>())), int>);
// bucket_loop_fix() only reads the chain head, and repairs through the segment index.
static_assert(std::is_same_v<decltype(std::declval<Directory &>().bucket_loop_fix(std::declval<const Dir *>(), 0, nullptr)), int>);
// dir_lookaside_insert() copies the evacuation block and the new entry into a block of its own.
static_assert(std::is_same_v<
              decltype(dir_lookaside_insert(std::declval<const EvacuationBlock *>(), nullptr, std::declval<const Dir *>())), int>);

DbgCtl dbg_ctl_cache_dir_test{"cache_dir_test"};

unsigned int regress_rand_seed = 0;

void
regress_rand_init(unsigned int i)
{
  regress_rand_seed = i;
}

static void
regress_rand_CacheKey(CacheKey *key)
{
  unsigned int *x = reinterpret_cast<unsigned int *>(key);
  for (int i = 0; i < 4; i++) {
    x[i] = next_rand(&regress_rand_seed);
  }
}

void
dir_corrupt_bucket(Dir *b, int s, StripeSM *stripe)
{
  // Never the head: bucket 0's head is at offset 0, the end-of-chain sentinel, so linking it to itself loops nothing.
  int length = stripe->directory.bucket_length(b, s);
  ink_release_assert(length >= 2);
  int  l   = 1 + static_cast<int>((length - 1) * ts::Random::drandom());
  Dir *e   = b;
  Dir *seg = stripe->directory.get_segment(s);
  for (int i = 0; i < l; i++) {
    ink_release_assert(e);
    e = next_dir(e, seg);
  }
  ink_release_assert(e);
  dir_set_next(e, dir_to_offset(e, seg));
}

} // namespace

class CacheDirTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    ink_hrtime ttime;

    REQUIRE(CacheProcessor::IsCacheEnabled() == CacheInitState::INITIALIZED);
    REQUIRE(gnstripes >= 1);

    StripeSM *stripe = gstripes[0];
    EThread  *thread = this_ethread();
    MUTEX_TRY_LOCK(lock, stripe->mutex, thread);
    if (!lock.is_locked()) {
      CONT_SCHED_LOCK_RETRY(this);
      return EVENT_DONE;
    }

    stripe->clear_dir();

    // coverity[var_decl]
    Dir dir;
    dir_clear(&dir);
    dir_set_phase(&dir, 0);
    dir_set_head(&dir, true);
    dir_set_offset(&dir, 1);

    stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;

    CacheKey key;
    rand_CacheKey(&key);

    int  s   = key.slice32(0) % stripe->directory.segments, i, j;
    Dir *seg = stripe->directory.get_segment(s);

    // test insert
    int inserted = 0;
    int free     = stripe->directory.freelist_length(s);
    int n        = free;
    while (n--) {
      if (!stripe->directory.insert(&key, stripe, &dir)) {
        break;
      }
      inserted++;
    }
    CHECK(static_cast<unsigned int>(inserted - free) <= 1);

    // test delete
    for (i = 0; i < stripe->directory.buckets; i++) {
      for (j = 0; j < DIR_DEPTH; j++) {
        dir_set_offset(dir_bucket_row(dir_bucket(i, seg), j), 0); // delete
      }
    }
    stripe->directory.clean_segment(s, stripe);
    int newfree = stripe->directory.freelist_length(s);
    CHECK(static_cast<unsigned int>(newfree - free) <= 1);

    // test insert-delete
    regress_rand_init(13);
    ttime = ink_get_hrtime();
    for (i = 0; i < newfree; i++) {
      regress_rand_CacheKey(&key);
      stripe->directory.insert(&key, stripe, &dir);
    }
    uint64_t us = (ink_get_hrtime() - ttime) / HRTIME_USECOND;
    // On windows us is sometimes 0. I don't know why.
    // printout the insert rate only if its not 0
    if (us) {
      Dbg(dbg_ctl_cache_dir_test, "insert rate = %d / second", static_cast<int>((newfree * static_cast<uint64_t>(1000000)) / us));
    }
    regress_rand_init(13);
    ttime = ink_get_hrtime();
    for (i = 0; i < newfree; i++) {
      const Dir *last_collision = nullptr;
      regress_rand_CacheKey(&key);
      CHECK(stripe->directory.probe(&key, stripe, &dir, &last_collision));
    }
    us = (ink_get_hrtime() - ttime) / HRTIME_USECOND;
    // On windows us is sometimes 0. I don't know why.
    // printout the probe rate only if its not 0
    if (us) {
      Dbg(dbg_ctl_cache_dir_test, "probe rate = %d / second", static_cast<int>((newfree * static_cast<uint64_t>(1000000)) / us));
    }

    for (int c = 0; c < stripe->directory.entries() * 0.75; c++) {
      regress_rand_CacheKey(&key);
      stripe->directory.insert(&key, stripe, &dir);
    }
    // Full, healthy chains in every segment must not read as corrupt.
    CHECK(stripe->directory.clear_corrupt_segments(DIR_OFFSET_MAX) == 0);

    Dir dir1;
    memset(static_cast<void *>(&dir1), 0, sizeof(dir1));
    int s1, b1;

    // Counted over the segment's rows: the chains are corrupt wherever this is used.
    auto count_segment_entries = [&](int seg_index) {
      Dir *seg_dir = stripe->directory.get_segment(seg_index);
      int  used    = 0;
      for (int b = 0; b < stripe->directory.buckets; b++) {
        for (int l = 0; l < DIR_DEPTH; l++) {
          if (dir_offset(dir_bucket_row(dir_bucket(b, seg_dir), l))) {
            used++;
          }
        }
      }
      return used;
    };

    // Give a bucket a fresh chain long enough that a walk has to leave the bucket's own rows, then loop it.
    auto corrupt_fresh_chain = [&]() {
      for (int i = 0; i < 5; i++) {
        stripe->directory.insert(&key, stripe, &dir1);
      }
      dir_corrupt_bucket(dir_bucket(b1, stripe->directory.get_segment(s1)), s1, stripe);
    };

    Dbg(dbg_ctl_cache_dir_test, "corrupt_bucket test");
    for (int ntimes = 0; ntimes < 10; ntimes++) {
      // Reset every iteration: Directory::check() fails from the first corruption onward, so without this only the
      // first iteration would assert anything.
      stripe->clear_dir();

      rand_CacheKey(&key);
      s1 = key.slice32(0) % stripe->directory.segments;
      b1 = key.slice32(1) % stripe->directory.buckets;

      dir_clear(&dir1);
      dir_set_offset(&dir1, 1);
      corrupt_fresh_chain();

      // Detection: a cycle makes the chain longer than its segment can hold.
      CHECK(!stripe->directory.check());
      CHECK(stripe->directory.bucket_length(dir_bucket(b1, stripe->directory.get_segment(s1)), s1) == -1);

      // A reader must terminate on a looped chain. Vary only slice32(2), the tag, so the probe lands on the same
      // segment and bucket but matches no entry and therefore walks the whole cycle.
      CacheKey miss_key = key;
      miss_key.u32[2]   = ~key.u32[2];
      Dir        probed;
      const Dir *probe_collision = nullptr;
      dir_clear(&probed);
      CHECK(stripe->directory.probe(&miss_key, stripe, &probed, &probe_collision) == 0);

      // The reader leaves the loop in place for a writer to repair.
      CHECK(!stripe->directory.check());

      // insert() only walks the chain once the bucket's own rows are full, which the chain above ensures, and that
      // walk must repair.
      stripe->directory.insert(&key, stripe, &dir1);
      CHECK(stripe->directory.check());

      // overwrite() repairs from its own walk, so give it a freshly corrupted chain.
      corrupt_fresh_chain();

      // Target an offset absent from the chain so the search actually walks it rather than matching the head entry
      // immediately.
      Dir absent;
      dir_clear(&absent);
      dir_set_offset(&absent, 999);
      stripe->directory.overwrite(&key, stripe, &dir1, &absent, false);
      CHECK(stripe->directory.check());

      // Wiping a segment must mark the directory dirty. CacheSync skips a directory whose dirty flag is clear, so a
      // repair that returns without mutating anything else would never reach disk and the loop would come back after
      // a crash. Each writer below returns before the flag is set for a normal mutation.
      corrupt_fresh_chain();
      stripe->directory.header->dirty = 0;
      CHECK(stripe->directory.remove(&key, stripe, &absent) == 0);
      CHECK(stripe->directory.check());
      CHECK(stripe->directory.header->dirty == 1);

      corrupt_fresh_chain();
      stripe->directory.header->dirty = 0;
      CHECK(stripe->directory.overwrite(&key, stripe, &dir1, &absent, true) == 0);
      CHECK(stripe->directory.check());
      CHECK(stripe->directory.header->dirty == 1);

      // dir_clean_bucket() and freelist_pop() reach init_segment() too; neither early return is otherwise observable.
      // The wipe is also the only thing that can debit the entries it discards.
      corrupt_fresh_chain();
      stripe->directory.header->dirty = 0;
      int64_t used_before             = ts::Metrics::Gauge::load(cache_rsb.direntries_used);
      int64_t vol_used_before         = ts::Metrics::Gauge::load(stripe->cache_vol->vol_rsb.direntries_used);
      int     discarded               = count_segment_entries(s1);
      CHECK(discarded > 0);
      CHECK(stripe->directory.bucket_loop_fix(dir_bucket(b1, stripe->directory.get_segment(s1)), s1, stripe) == 1);
      CHECK(stripe->directory.check());
      CHECK(stripe->directory.header->dirty == 1);
      CHECK(count_segment_entries(s1) == 0);
      CHECK(ts::Metrics::Gauge::load(cache_rsb.direntries_used) == used_before - discarded);
      CHECK(ts::Metrics::Gauge::load(stripe->cache_vol->vol_rsb.direntries_used) == vol_used_before - discarded);

      // A walk that finds no loop wipes nothing, so it must leave the flag and the gauges alone.
      stripe->directory.header->dirty = 0;
      used_before                     = ts::Metrics::Gauge::load(cache_rsb.direntries_used);
      vol_used_before                 = ts::Metrics::Gauge::load(stripe->cache_vol->vol_rsb.direntries_used);
      CHECK(stripe->directory.bucket_loop_fix(dir_bucket(b1, stripe->directory.get_segment(s1)), s1, stripe) == 0);
      CHECK(stripe->directory.header->dirty == 0);
      CHECK(ts::Metrics::Gauge::load(cache_rsb.direntries_used) == used_before);
      CHECK(ts::Metrics::Gauge::load(stripe->cache_vol->vol_rsb.direntries_used) == vol_used_before);
    }

    // dir_check() tags every entry it walks into a fixed-size array, so it must stop on a corrupt chain. It repairs
    // nothing: its freelist_length() walks the free list, not the bucket chain.
    stripe->clear_dir();
    rand_CacheKey(&key);
    s1                                = key.slice32(0) % stripe->directory.segments;
    b1                                = key.slice32(1) % stripe->directory.buckets;
    stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;
    dir_clear(&dir1);
    dir_set_offset(&dir1, 1);
    corrupt_fresh_chain();
    CHECK(!stripe->directory.check());
    CHECK(stripe->dir_check() == 0);
    CHECK(!stripe->directory.check());

    // A loop trips dir_check()'s revisit detector long before the bound. Only an overlong acyclic chain reaches it:
    // thread bucket 0's head through every non-head row and on into bucket 1's head, one past max_bucket_depth().
    // The assertion that matters is the absent chain_tag overrun, which the sanitizer builds catch.
    stripe->clear_dir();
    stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;
    {
      Dir *seg_dir   = stripe->directory.get_segment(0);
      auto link_next = [&](int64_t index, int64_t next_index) {
        Dir *e = dir_in_seg(seg_dir, index);
        dir_clear(e);
        dir_set_offset(e, 1);
        dir_set_next(e, next_index);
      };
      int64_t prev = 0;
      for (int64_t b = 0; b < stripe->directory.buckets; b++) {
        for (int64_t l = 1; l < DIR_DEPTH; l++) {
          link_next(prev, b * DIR_DEPTH + l);
          prev = b * DIR_DEPTH + l;
        }
      }
      link_next(prev, DIR_DEPTH);
      link_next(DIR_DEPTH, 0);
      CHECK(stripe->directory.bucket_length(dir_bucket(0, seg_dir), 0) == -1);
    }
    CHECK(stripe->dir_check() == 0);

    stripe->clear_dir();

    Dbg(dbg_ctl_cache_dir_test, "stale entry test");
    {
      rand_CacheKey(&key);
      s1 = key.slice32(0) % stripe->directory.segments;
      b1 = key.slice32(1) % stripe->directory.buckets;

      // Out of phase and behind the write cursor is what a cache cycle wrap leaves behind: the entry's blocks have
      // been overwritten, so it is stale.
      dir_clear(&dir1);
      dir_set_offset(&dir1, 1);
      dir_set_phase(&dir1, !stripe->directory.header->phase);
      stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;
      REQUIRE(!stripe->dir_valid(&dir1));
      REQUIRE(stripe->directory.insert(&key, stripe, &dir1));

      Dir *bucket = dir_bucket(b1, stripe->directory.get_segment(s1));
      REQUIRE(dir_offset(bucket) == 1);

      Dir        probed;
      const Dir *stale_collision = nullptr;
      dir_clear(&probed);
      CHECK(stripe->directory.probe(&key, stripe, &probed, &stale_collision) == 0);
      CHECK(dir_offset(bucket) == 1);

      stripe->directory.clean_segment(s1, stripe);
      CHECK(dir_offset(bucket) == 0);
    }
    stripe->clear_dir();

    Dbg(dbg_ctl_cache_dir_test, "stale entry ahead of a live one test");
    {
      rand_CacheKey(&key);
      s1 = key.slice32(0) % stripe->directory.segments;
      b1 = key.slice32(1) % stripe->directory.buckets;

      stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;

      Dir stale;
      dir_clear(&stale);
      dir_set_offset(&stale, 1);
      dir_set_phase(&stale, !stripe->directory.header->phase);
      REQUIRE(!stripe->dir_valid(&stale));
      REQUIRE(stripe->directory.insert(&key, stripe, &stale));

      Dir live;
      dir_clear(&live);
      dir_set_offset(&live, 2);
      dir_set_phase(&live, stripe->directory.header->phase);
      REQUIRE(stripe->dir_valid(&live));
      REQUIRE(stripe->directory.insert(&key, stripe, &live));

      Dir *bucket = dir_bucket(b1, stripe->directory.get_segment(s1));
      REQUIRE(dir_offset(bucket) == 1);

      Dir        probed;
      const Dir *collision = nullptr;
      dir_clear(&probed);
      CHECK(stripe->directory.probe(&key, stripe, &probed, &collision) == 1);
      CHECK(dir_offset(&probed) == 2);
      CHECK(dir_offset(bucket) == 1);

      // Resuming must step past the live entry without restarting from the head, or it would hand the same entry back.
      CHECK(stripe->directory.probe(&key, stripe, &probed, &collision) == 0);

      stripe->directory.clean_segment(s1, stripe);
      CHECK(dir_offset(bucket) == 2);
      collision = nullptr;
      CHECK(stripe->directory.probe(&key, stripe, &probed, &collision) == 1);
      CHECK(dir_offset(&probed) == 2);
    }
    stripe->clear_dir();

    Dbg(dbg_ctl_cache_dir_test, "stale and live entries sharing an offset test");
    {
      rand_CacheKey(&key);
      s1 = key.slice32(0) % stripe->directory.segments;
      b1 = key.slice32(1) % stripe->directory.buckets;

      Dir stale;
      dir_clear(&stale);
      dir_set_offset(&stale, 1);
      dir_set_phase(&stale, !stripe->directory.header->phase);

      Dir live;
      dir_clear(&live);
      dir_set_offset(&live, 1);
      dir_set_phase(&live, stripe->directory.header->phase);

      auto insert_stale_then_live = [&]() {
        stripe->clear_dir();
        stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;
        REQUIRE(!stripe->dir_valid(&stale));
        REQUIRE(stripe->dir_valid(&live));
        REQUIRE(stripe->directory.insert(&key, stripe, &stale));
        REQUIRE(stripe->directory.insert(&key, stripe, &live));
      };

      Dir        probed;
      const Dir *collision = nullptr;

      insert_stale_then_live();
      CHECK(stripe->directory.remove(&key, stripe, &live) == 1);
      Dir *bucket = dir_bucket(b1, stripe->directory.get_segment(s1));
      CHECK(dir_phase(bucket) == dir_phase(&stale));
      CHECK(stripe->directory.probe(&key, stripe, &probed, &collision) == 0);

      insert_stale_then_live();
      Dir moved = live;
      dir_set_offset(&moved, 2);
      CHECK(stripe->directory.overwrite(&key, stripe, &moved, &live, true) == 1);
      bucket = dir_bucket(b1, stripe->directory.get_segment(s1));
      CHECK(dir_phase(bucket) == dir_phase(&stale));
      CHECK(dir_offset(bucket) == 1);
      collision = nullptr;
      CHECK(stripe->directory.probe(&key, stripe, &probed, &collision) == 1);
      CHECK(dir_offset(&probed) == 2);
    }
    stripe->clear_dir();

    // A torn directory can leave a bucket chain running into the free list. Without a loop the bounded walks never
    // notice, yet cleaning that chain pushes each free entry back onto the free list it is still linked from, looping
    // the free list; with a loop further down the free list, cleanup instead churns until the bound trips.
    Dbg(dbg_ctl_cache_dir_test, "bucket chain into the free list test");
    for (bool free_list_loops : {false, true}) {
      stripe->clear_dir();
      stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;

      int  s       = 0;
      Dir *seg_dir = stripe->directory.get_segment(s);

      auto free_entry_at = [&](int hops) {
        Dir *e = dir_from_offset(stripe->directory.header->freelist[s], seg_dir);
        for (int i = 0; i < hops; i++) {
          ink_release_assert(e);
          e = next_dir(e, seg_dir);
        }
        ink_release_assert(e);
        return e;
      };

      Dir *head = dir_bucket(3, seg_dir);
      dir_clear(head);
      dir_set_offset(head, 1);
      dir_set_phase(head, stripe->directory.header->phase);
      REQUIRE(stripe->dir_valid(head));
      dir_set_next(head, dir_to_offset(free_entry_at(100), seg_dir));
      if (free_list_loops) {
        dir_set_next(free_entry_at(400), dir_to_offset(free_entry_at(300), seg_dir));
      }

      CHECK(!stripe->directory.segment_links_valid(s));

      stripe->directory.header->dirty = 0;
      CHECK(stripe->directory.clear_corrupt_segments(DIR_OFFSET_MAX) == 1);
      CHECK(stripe->directory.header->dirty == 1);
      CHECK(stripe->directory.segment_links_valid(s));
      CHECK(dir_offset(head) == 0);
      CHECK(stripe->directory.freelist_length(s) == (DIR_DEPTH - 1) * stripe->directory.buckets);

      stripe->directory.clean_segment(s, stripe);
      CHECK(stripe->directory.segment_links_valid(s));
    }
    stripe->clear_dir();

    // dir_valid() has no upper bound for an out of phase entry, so a corrupt entry can point past the stripe.
    SECTION("entry offset past the stripe")
    {
      stripe->directory.header->agg_pos = stripe->directory.header->write_pos += 1024;

      int         s          = 0;
      const off_t data_end   = stripe->skip + stripe->len;
      const off_t max_offset = stripe->offset_to_vol_offset(data_end - 1);
      Dir        *head       = dir_bucket(3, stripe->directory.get_segment(s));

      dir_clear(head);
      dir_set_offset(head, max_offset);
      dir_set_phase(head, !stripe->directory.header->phase);
      CHECK(stripe->vol_offset(head) < data_end);
      CHECK(stripe->directory.clear_corrupt_segments(max_offset) == 0);

      dir_set_offset(head, max_offset + 1);
      REQUIRE(stripe->dir_valid(head));
      CHECK(stripe->vol_offset(head) >= data_end);
      CHECK(stripe->directory.segment_links_valid(s));
      CHECK(stripe->directory.clear_corrupt_segments(max_offset) == 1);
      CHECK(dir_offset(head) == 0);
    }
    stripe->clear_dir();

    // Teardown
    test_done();
    delete this;

    return EVENT_DONE;
  }
};

TEST_CASE("CacheDir")
{
  init_cache(0);

  CacheDirTest *init = new CacheDirTest;

  this_ethread()->schedule_imm(init);
  this_thread()->execute();

  return;
}
