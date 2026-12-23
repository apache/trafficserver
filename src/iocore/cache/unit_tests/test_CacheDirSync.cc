/** @file

  Tests of the periodic sync of a cache directory to disk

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

#include "../P_CacheDir.h"
#include "../P_CacheInternal.h"

#include <cstring>
#include <memory>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr int  MIN_OBJECT_SIZE     = 1000; ///< Small, for a directory of several segments in the small test stripe.
constexpr int  ENTRIES_PER_SEGMENT = 300;
constexpr int  BUCKETS_IN_USE      = 8; ///< Few, so that chains outgrow their buckets and take rows from the free list.
constexpr int  CHANGES_PER_STEP    = 20;
constexpr int  BLOCKS_PER_ENTRY    = 16;
constexpr auto POLL_INTERVAL       = HRTIME_MSECONDS(5);

struct FreeDeleter {
  void
  operator()(char *p) const
  {
    ats_free(p);
  }
};
using Buffer = std::unique_ptr<char, FreeDeleter>;

Buffer
new_buffer(size_t size)
{
  return Buffer{static_cast<char *>(ats_memalign(ats_pagesize(), size))};
}

/// A key and the directory entry inserted for it.
struct Object {
  CacheKey key;
  Dir      dir;
};

/** Steps a CacheSync by hand, changing the stripe's directory between the steps.
 *
 * The stripe and the sync stay locked during the steps of a case, so nothing else runs either.
 */
class CacheDirSyncTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(gnstripes >= 1);
    _stripe = gstripes[0];
    REQUIRE(_stripe->directory.segments >= 3);

    cache_config_dir_sync_delay     = 1;
    cache_config_dir_sync_max_write = 1 << 20;

    SET_HANDLER(&CacheDirSyncTest::run);
    return this->run(EVENT_IMMEDIATE, nullptr);
  }

  int
  run(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    EThread *thread = this_ethread();
    MUTEX_TRY_LOCK(sync_lock, _sync.mutex, thread);
    MUTEX_TRY_LOCK(stripe_lock, _stripe->mutex, thread);
    if (!sync_lock.is_locked() || !stripe_lock.is_locked()) {
      thread->schedule_in(this, POLL_INTERVAL);
      return EVENT_DONE;
    }

    if (_expected_copy == nullptr) {
      test_disk_fails_during_copy();
      test_shutdown_during_copy();
      test_copy_of_changing_directory();
    } else if (_sync.next_segment < 0) {
      check_disk_has_expected_copy();
      _sync.trigger->cancel_action();
      _sync.trigger = nullptr;
      test_done();
      return EVENT_DONE;
    }
    thread->schedule_in(this, POLL_INTERVAL);
    return EVENT_DONE;
  }

private:
  /// Adds an object to segment @a s, as a writer does once its data is in the aggregation buffer.
  Object
  add_object(int s)
  {
    Object object;
    do {
      rand_CacheKey(&object.key);
    } while (static_cast<int>(object.key.slice32(0) % _stripe->directory.segments) != s);
    object.key.u32[1] = object.key.slice32(1) % BUCKETS_IN_USE;

    StripeHeaderFooter *header = _stripe->directory.header;
    dir_clear(&object.dir);
    dir_set_offset(&object.dir, _stripe->offset_to_vol_offset(header->write_pos));
    dir_set_phase(&object.dir, header->phase);
    dir_set_head(&object.dir, true);
    header->agg_pos = header->write_pos += BLOCKS_PER_ENTRY * CACHE_BLOCK_SIZE;
    REQUIRE(_stripe->directory.insert(&object.key, _stripe, &object.dir) == 1);
    return object;
  }

  bool
  has_entry(Object const &object)
  {
    Dir        found;
    const Dir *collision = nullptr;
    while (_stripe->directory.probe(&object.key, _stripe, &found, &collision)) {
      if (dir_offset(&found) == dir_offset(&object.dir)) {
        return true;
      }
    }
    return false;
  }

  /// Fills a new directory, and points the sync at it.
  void
  begin()
  {
    uint32_t const serial = _stripe->directory.header->sync_serial;
    _stripe->clear_dir();
    _stripe->directory.header->sync_serial = _stripe->directory.footer->sync_serial = serial;
    _objects.assign(_stripe->directory.segments, {});
    for (int s = 0; s < _stripe->directory.segments; ++s) {
      for (int i = 0; i < ENTRIES_PER_SEGMENT; ++i) {
        _objects[s].push_back(add_object(s));
      }
    }
    _sync.stripe_indices = {0};
    _sync.current_index  = 0;
    REQUIRE(_sync.next_segment < 0);
  }

  void
  step()
  {
    _sync.handleEvent(EVENT_INTERVAL, nullptr);
  }

  /** Adds new objects to, and removes old ones from, every segment.
   *
   * In that order: the free list is last in, first out, so adding after removing would give it back the head it had.
   */
  void
  change_directory(std::vector<Object> &added)
  {
    for (int s = 0; s < _stripe->directory.segments; ++s) {
      for (int i = 0; i < CHANGES_PER_STEP; ++i) {
        added.push_back(add_object(s));
        Object gone = _objects[s].back();
        _objects[s].pop_back();
        REQUIRE(_stripe->directory.remove(&gone.key, _stripe, &gone.dir) == 1);
      }
    }
  }

  Buffer
  read_disk_copy(uint32_t serial)
  {
    size_t const dirlen = _stripe->dirlen();
    Buffer       copy   = new_buffer(dirlen);
    REQUIRE(pread(_stripe->fd, copy.get(), dirlen, _stripe->skip + ((serial & 1) ? dirlen : 0)) == static_cast<ssize_t>(dirlen));
    return copy;
  }

  // The copy takes a step per segment. Whatever changes in between, each segment of it must be sound, and recovery from it
  // must keep what was there throughout and nothing that was written after the start.
  void
  test_copy_of_changing_directory()
  {
    begin();
    Directory   &directory = _stripe->directory;
    off_t const  start_pos = directory.header->write_pos;
    size_t const dirlen    = _stripe->dirlen();

    std::vector<Object> added;
    for (int s = 0; s < directory.segments; ++s) {
      step();
      CHECK(_sync.next_segment == s + 1);
      CHECK(_stripe->dir_sync_in_progress);
      CHECK((_sync.writepos > 0) == (s + 1 == directory.segments));
      change_directory(added);
    }
    CHECK(directory.header->dirty == 1);

    _expected_serial = directory.header->sync_serial;
    _expected_copy   = new_buffer(dirlen);
    memcpy(_expected_copy.get(), _sync.buf, dirlen);

    // Stand the copy in for the directory, as a restart would, and recover as handle_recover_from_data() does.
    Buffer live = new_buffer(dirlen);
    memcpy(live.get(), directory.raw_dir, dirlen);
    memcpy(directory.raw_dir, _expected_copy.get(), dirlen);

    CHECK(directory.header->write_pos == start_pos);
    CHECK(directory.header->sync_serial == directory.footer->sync_serial);
    CHECK(directory.clear_corrupt_segments(_stripe->offset_to_vol_offset(_stripe->skip + _stripe->len - 1)) == 0);
    int copied_after_start = 0;
    for (off_t i = 0; i < directory.entries(); ++i) {
      copied_after_start += dir_offset(directory.get_entry(i)) >= _stripe->offset_to_vol_offset(start_pos);
    }
    CHECK(copied_after_start > 0);

    directory.cleanup(_stripe);
    for (off_t i = 0; i < directory.entries(); ++i) {
      REQUIRE(dir_offset(directory.get_entry(i)) < _stripe->offset_to_vol_offset(start_pos));
    }
    int missing = 0;
    for (auto const &segment : _objects) {
      for (Object const &object : segment) {
        missing += !has_entry(object);
      }
    }
    CHECK(missing == 0);

    memcpy(directory.raw_dir, live.get(), dirlen);
  }

  // Shutdown writes the directory as it is, where the unfinished sync was going to.
  void
  test_shutdown_during_copy()
  {
    begin();
    step();
    CHECK(_sync.next_segment == 1);
    uint32_t const      serial = _stripe->directory.header->sync_serial;
    std::vector<Object> added;
    change_directory(added);

    _stripe->shutdown(this_ethread());
    MUTEX_UNTAKE_LOCK(_stripe->mutex, this_ethread());

    CHECK(_stripe->directory.header->sync_serial == serial);
    Buffer copy = read_disk_copy(serial);
    CHECK(memcmp(copy.get(), _stripe->directory.raw_dir, _stripe->dirlen()) == 0);

    _sync.next_segment            = -1;
    _stripe->dir_sync_in_progress = false;
  }

  // The sync leaves a stripe whose disk went bad, without writing to it, and starts from the first segment next time.
  void
  test_disk_fails_during_copy()
  {
    begin();
    step();
    CHECK(_sync.next_segment == 1);

    SET_DISK_BAD(_stripe->disk);
    step();
    SET_DISK_OKAY(_stripe->disk);
    CHECK(_sync.next_segment < 0);
    CHECK(_sync.writepos == 0);
    CHECK(_sync.current_index == 0);

    _stripe->dir_sync_in_progress = false;
  }

  void
  check_disk_has_expected_copy()
  {
    CHECK(_sync.writepos == 0);
    CHECK(!_stripe->dir_sync_in_progress);
    Buffer copy = read_disk_copy(_expected_serial);
    CHECK(memcmp(copy.get(), _expected_copy.get(), _stripe->dirlen()) == 0);
  }

  CacheSync                        _sync;
  StripeSM                        *_stripe = nullptr;
  std::vector<std::vector<Object>> _objects; ///< By segment, the objects from before the sync that are still there.
  Buffer                           _expected_copy;
  uint32_t                         _expected_serial = 0;
};

} // namespace

TEST_CASE("CacheDirSync", "[cache][dir_sync]")
{
  REQUIRE(RecSetRecordInt("proxy.config.cache.min_average_object_size", MIN_OBJECT_SIZE, REC_SOURCE_EXPLICIT) == REC_ERR_OKAY);
  init_cache(0);

  auto test = std::make_unique<CacheDirSyncTest>();
  this_ethread()->schedule_imm(test.get());
  this_thread()->execute();
}
