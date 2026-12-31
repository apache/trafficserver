/** @file

  Unit tests for StripeSM::shutdown with a shm-backed directory. These need shm actually enabled, which is a process-wide
  mode, so they live in their own binary rather than alongside the heap-backed stripe tests.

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

#include "../CacheShm.h"
#include "shared/cache_shm/Layout.h"
#include "shared/cache_shm/Purge.h"
#include "../P_CacheInternal.h"

#include "iocore/cache/Store.h"
#include "records/RecCore.h"
#include "tsutil/PostScript.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

// Our own prefix so these can never touch a real instance's segments.
// Per process: POSIX shm names are system global and every TEST_CASE runs as its own
// ctest process, so a fixed word would let concurrent cases fight over one segment.
// Length budget: the word becomes "/<word>-control", so len(word) must stay under
// MAX_SHM_NAME_LEN - 9 == 22. Seven characters plus a pid leaves ample room.
std::string const &
test_prefix_word()
{
  static std::string const word{"atsunit" + std::to_string(getpid())};
  return word;
}

// False when shm is unavailable here, e.g. a sandbox forbidding shm_open, so the test skips rather than fails.
bool
enable_shm()
{
  REQUIRE(RecSetRecordInt("proxy.config.cache.shm.enabled", 1, REC_SOURCE_EXPLICIT) == REC_ERR_OKAY);
  REQUIRE(RecSetRecordString("proxy.config.cache.shm.name_prefix", test_prefix_word().c_str(), REC_SOURCE_EXPLICIT) ==
          REC_ERR_OKAY);

  Store store;
  CacheShm::initialize(store);
  return CacheShm::mode() != CacheShm::Mode::Disabled;
}

// shm_unlink only removes the name and live mappings stay valid, so this is safe while a stripe still holds one.
void
unlink_test_segments()
{
  const std::string prefix = cache_shm::normalize_name_prefix(test_prefix_word());
  shm_unlink(cache_shm::control_segment_name(prefix).c_str());
  for (uint32_t i = 0; i < 4; ++i) {
    shm_unlink(cache_shm::stripe_segment_name(prefix, i).c_str());
  }
}

// The trust mark lives in the control segment, so shutdown can never reach it through raw_dir. Reads it back the way
// traffic_ctl does, out of a second mapping of the same object.
bool
stripe_marked_untrusted(uint32_t idx)
{
  const std::string prefix = cache_shm::normalize_name_prefix(test_prefix_word());
  int               fd     = shm_open(cache_shm::control_segment_name(prefix).c_str(), O_RDONLY, 0600);
  REQUIRE(fd >= 0);
  void *addr = mmap(nullptr, cache_shm::CONTROL_SIZE, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  REQUIRE(addr != MAP_FAILED);
  auto      *ctrl   = static_cast<cache_shm::CacheShmControl *>(addr);
  const bool marked = idx < ctrl->stripe_count && ctrl->stripes[idx].dir_untrusted != 0;
  munmap(addr, cache_shm::CONTROL_SIZE);
  return marked;
}

// Refusing a marked entry must reuse its slot, or stripe_count creeps toward MAX_STRIPES across restarts.
uint32_t
control_stripe_count()
{
  const std::string prefix = cache_shm::normalize_name_prefix(test_prefix_word());
  int               fd     = shm_open(cache_shm::control_segment_name(prefix).c_str(), O_RDONLY, 0600);
  REQUIRE(fd >= 0);
  void *addr = mmap(nullptr, cache_shm::CONTROL_SIZE, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  REQUIRE(addr != MAP_FAILED);
  const uint32_t count = static_cast<cache_shm::CacheShmControl *>(addr)->stripe_count;
  munmap(addr, cache_shm::CONTROL_SIZE);
  return count;
}

// Stands in for another local account planting a segment under our name: the bytes we left behind, in an object other
// users may write. A fresh object, because macOS allows one ftruncate per shm object and refuses fchmod on it.
bool
replant_open_to_others(const std::string &name, std::size_t size)
{
  std::string bytes(size, '\0');
  int         fd = shm_open(name.c_str(), O_RDONLY, 0);
  if (fd < 0) {
    return false;
  }
  void *addr = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (addr == MAP_FAILED) {
    return false;
  }
  std::memcpy(bytes.data(), addr, size);
  munmap(addr, size);

  shm_unlink(name.c_str());
  const mode_t old_mask = umask(0);
  fd                    = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0666);
  umask(old_mask);
  if (fd < 0) {
    return false;
  }
  bool ok = ftruncate(fd, static_cast<off_t>(size)) == 0;
  if (ok) {
    addr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok   = addr != MAP_FAILED;
    if (ok) {
      std::memcpy(addr, bytes.data(), size);
      munmap(addr, size);
    }
  }
  close(fd);
  return ok;
}

// Reaches the protected gate StripeSM::init() consults before fast-attaching.
struct GateStripe : public StripeSM {
  using StripeSM::StripeSM;
  bool
  shm_directory_is_valid()
  {
    return this->_shm_directory_is_valid();
  }
};

// Reaches the protected aggregation buffer so a shutdown flush failure can be staged.
struct AggStripe : public StripeSM {
  using StripeSM::StripeSM;
  void
  stage_pending_bytes(int nbytes)
  {
    this->_write_buffer.seek(nbytes);
  }
};

} // namespace

// The mark that drops a stripe next start must not be written through raw_dir: directory.header aliases it, and both the
// shutdown pwrite and the periodic dir sync copy that buffer to disk, so a mark there clears the stripe instead.
TEST_CASE("StripeSM::shutdown marks the stripe untrusted without touching the directory", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    StripeSM stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;

    auto *file{attach_tmpfile_to_stripe(stripe)};

    // The directory must really live in shm, or the invalidation under test is a no-op.
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));

    stripe.clear_dir();
    REQUIRE(stripe.directory.header->magic == STRIPE_MAGIC);

    // Together these take the invalidate-then-still-write path.
    stripe.io.aiocb.aio_fildes     = stripe.fd;
    stripe.directory.header->dirty = 1;

    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.shutdown(this_ethread());
    }
    // shutdown() keeps the stripe locked until process exit, and a held mutex cannot be destroyed with the stripe.
    MUTEX_UNTAKE_LOCK(stripe.mutex, this_ethread());

    // The mark goes to the control segment; raw_dir -- which is also the pwrite source -- must come through untouched, so
    // the disk copy stays loadable.
    CHECK(stripe_marked_untrusted(0));
    CHECK(stripe.directory.header->magic == STRIPE_MAGIC);

    StripeHeaderFooter on_disk{};
    std::size_t        headers_read{};
    const uint32_t     sync_serial = stripe.directory.footer->sync_serial;
    fseek(file, stripe.skip + ((sync_serial & 1) ? stripe.dirlen() : 0), SEEK_SET);
    headers_read = fread(&on_disk, sizeof(on_disk), 1, file);
    REQUIRE(1 == headers_read);

    CHECK(STRIPE_MAGIC == on_disk.magic);
    CHECK(sync_serial == on_disk.sync_serial);
  }

  unlink_test_segments();
}

// The mark only pays off if the next start honours it. A clean reuse runs first so a fresh segment in the second half
// cannot be mistaken for the control segment having been dropped for some unrelated reason.
TEST_CASE("An untrusted stripe entry is recreated instead of attached", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  constexpr std::size_t dir_size = 8192;
  constexpr const char *key      = " 0:99";
  constexpr char        sentinel = 0x5a;

  char *first = CacheShm::attach_or_create_stripe(key, dir_size);
  REQUIRE(first != nullptr);
  first[0] = sentinel;
  CacheShm::mark_clean_shutdown();
  CacheShm::detach_stripe(first);
  const uint32_t count_before = control_stripe_count();

  // Baseline: an unmarked entry is reused, so the sentinel survives the restart.
  CacheShm::release_for_test();
  REQUIRE(enable_shm());
  REQUIRE(CacheShm::mode() == CacheShm::Mode::AttachExisting);
  char *reattached = CacheShm::attach_or_create_stripe(key, dir_size);
  REQUIRE(reattached != nullptr);
  REQUIRE(reattached[0] == sentinel);

  reattached[0] = sentinel;
  CacheShm::invalidate_stripe_directory(reattached);
  CacheShm::mark_clean_shutdown();
  CacheShm::detach_stripe(reattached);

  // Same key, same size, entry still present -- but marked, so a fresh (zero-filled) segment must come back instead.
  CacheShm::release_for_test();
  REQUIRE(enable_shm());
  REQUIRE(CacheShm::mode() == CacheShm::Mode::AttachExisting);
  char *fresh = CacheShm::attach_or_create_stripe(key, dir_size);
  REQUIRE(fresh != nullptr);
  CHECK(fresh[0] == 0);
  // Refusing the entry must reuse its slot, not orphan it for finalize_attach: a run that never reaches finalize would
  // otherwise leak a slot per restart, and both segments would be mapped at once.
  CHECK(control_stripe_count() == count_before);
  CHECK(!stripe_marked_untrusted(0));
  CacheShm::detach_stripe(fresh);

  unlink_test_segments();
}

// Every gate on the control segment is a value its writer chooses, so one that other users can write proves nothing about
// who wrote it.
TEST_CASE("A control segment other users can write is not attached", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  // A clean run leaves a control segment that passes every other gate.
  CacheShm::mark_clean_shutdown();
  CacheShm::release_for_test();
  const std::string prefix = cache_shm::normalize_name_prefix(test_prefix_word());
  REQUIRE(replant_open_to_others(cache_shm::control_segment_name(prefix), cache_shm::CONTROL_SIZE));

  CHECK_FALSE(enable_shm());

  unlink_test_segments();
}

// _shm_directory_is_valid() checks the directory once, at attach. Anyone else holding a writable mapping can rewrite its
// links and offsets afterwards, so the stripe segment must be ours even when the control segment is.
TEST_CASE("A stripe segment other users can write is recreated instead of attached", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  constexpr std::size_t dir_size = 8192;
  constexpr const char *key      = " 0:99";
  constexpr char        sentinel = 0x5a;

  char *first = CacheShm::attach_or_create_stripe(key, dir_size);
  REQUIRE(first != nullptr);
  first[0] = sentinel;
  CacheShm::mark_clean_shutdown();
  CacheShm::detach_stripe(first);
  CacheShm::release_for_test();

  const std::string prefix = cache_shm::normalize_name_prefix(test_prefix_word());
  REQUIRE(replant_open_to_others(cache_shm::stripe_segment_name(prefix, 0), dir_size));

  REQUIRE(enable_shm());
  REQUIRE(CacheShm::mode() == CacheShm::Mode::AttachExisting);
  char *fresh = CacheShm::attach_or_create_stripe(key, dir_size);
  REQUIRE(fresh != nullptr);
  CHECK(fresh[0] == 0);
  CacheShm::detach_stripe(fresh);

  unlink_test_segments();
}

// The other invalidate caller, and the only one that returns before the directory write: a bad disk must still be marked,
// but nothing may be pushed to a disk we already gave up on.
TEST_CASE("StripeSM::shutdown marks a bad disk's stripe without writing to it", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    StripeSM stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;

    auto *file{attach_tmpfile_to_stripe(stripe)};
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));

    disk.hw_sector_size = 512;
    stripe.clear_dir();
    stripe.directory.header->dirty = 1;
    const uint32_t serial_before   = stripe.directory.header->sync_serial;

    SET_DISK_BAD((&disk));
    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.shutdown(this_ethread());
    }
    // shutdown() keeps the stripe locked until process exit, and a held mutex cannot be destroyed with the stripe.
    MUTEX_UNTAKE_LOCK(stripe.mutex, this_ethread());

    CHECK(stripe_marked_untrusted(0));
    CHECK(stripe.directory.header->magic == STRIPE_MAGIC);
    // Returned before the sync, so neither the serial nor the untouched A/B slot moved.
    CHECK(stripe.directory.header->sync_serial == serial_before);

    StripeHeaderFooter on_disk{};
    std::size_t        headers_read{};
    fseek(file, stripe.skip + (((serial_before + 1) & 1) ? stripe.dirlen() : 0), SEEK_SET);
    headers_read = fread(&on_disk, sizeof(on_disk), 1, file);
    // Short read means the slot the sync would have used was never written at all, which is the point.
    CHECK((headers_read == 0 || on_disk.sync_serial != serial_before + 1));
  }

  unlink_test_segments();
}

// dir_prev carries tag/phase/head/pinned on an in-use entry, so bounds-checking it there compares flag bits against the
// entry count. This stripe has 4 entries per segment against a head bit of 8192, so a healthy directory looked corrupt.
TEST_CASE("A small stripe's directory validates with in-use entries", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;
    attach_tmpfile_to_stripe(stripe);
    // clear_dir() seeds header->sector_size from the disk, and the validator rejects 0.
    disk.hw_sector_size = 512;
    stripe.clear_dir();

    REQUIRE(static_cast<int64_t>(stripe.directory.buckets) * DIR_DEPTH < (1 << 13));
    REQUIRE(stripe.shm_directory_is_valid());

    // Flagged the way a real first fragment is.
    Dir *e = stripe.directory.dir;
    dir_set_offset(e, 1);
    dir_set_head(e, 1);
    dir_set_tag(e, 0xfff);
    REQUIRE(dir_prev(e) > static_cast<int64_t>(stripe.directory.buckets) * DIR_DEPTH);

    CHECK(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// A live entry's offset feeds CacheVC::handleRead, where an offset past the stripe truncates the read length to a negative
// -- so huge unsigned -- value. dir_valid() is no help: an out-of-phase entry is bounded from below only.
TEST_CASE("A directory entry starting past the stripe fails the attach gate", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol    = &cache_vol;
    disk.hw_sector_size = 512;
    attach_tmpfile_to_stripe(stripe);
    stripe.clear_dir();
    REQUIRE(stripe.shm_directory_is_valid());

    // The last entry that still *starts* inside the stripe has to pass: its extent may legitimately overhang the end,
    // which is exactly what handleRead's truncation is for, so bounding the extent would reject healthy directories.
    Dir *e = stripe.directory.dir;
    dir_set_offset(e, stripe.offset_to_vol_offset(stripe.skip + stripe.len) - 1);
    dir_set_head(e, 1);
    REQUIRE(stripe.vol_offset(e) < stripe.skip + stripe.len);
    CHECK(stripe.shm_directory_is_valid());

    // One block on, the read would start at or past the end of the stripe.
    dir_set_offset(e, dir_offset(e) + 1);
    REQUIRE(stripe.vol_offset(e) >= stripe.skip + stripe.len);
    CHECK_FALSE(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// A cycle in a segment's free list is made of in-range links, so the per-entry bounds pass, and check_segment() walks the
// bucket chains rather than the free list. Left unchecked, freelist_pop() writes a link over a live entry's tag bits.
TEST_CASE("A cyclic segment free list fails the attach gate", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol    = &cache_vol;
    disk.hw_sector_size = 512;
    attach_tmpfile_to_stripe(stripe);
    stripe.clear_dir();
    REQUIRE(stripe.shm_directory_is_valid());

    Dir           *seg  = stripe.directory.get_segment(0);
    const uint16_t head = stripe.directory.header->freelist[0];
    Dir           *next = dir_in_seg(seg, dir_next(dir_in_seg(seg, head)));
    REQUIRE(dir_next(dir_in_seg(seg, head)) != 0);

    // Point the head's successor back at the head. Both links stay inside the segment, and no bucket chain is touched.
    dir_set_next(next, head);

    CHECK_FALSE(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// What a walk from the free-list head cannot see. Directory::insert() unlinks an empty row from the free list and only
// then fills it; a shutdown torn in between leaves that row empty, off the free list, out of every bucket chain, and still
// holding its old links -- so the next insert to pick it writes through them into a live chain.
TEST_CASE("An entry unlinked from the free list but never filled fails the attach gate", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol    = &cache_vol;
    disk.hw_sector_size = 512;
    attach_tmpfile_to_stripe(stripe);
    stripe.clear_dir();
    REQUIRE(stripe.shm_directory_is_valid());

    Dir           *seg  = stripe.directory.get_segment(0);
    const uint16_t head = stripe.directory.header->freelist[0];
    Dir           *torn = dir_in_seg(seg, dir_next(dir_in_seg(seg, head)));
    REQUIRE(dir_next(dir_in_seg(seg, head)) != 0);
    REQUIRE(dir_next(torn) != 0);

    // Exactly what Directory::unlink_from_freelist() does, leaving torn's own links untouched and its offset still 0.
    dir_set_next(dir_in_seg(seg, dir_prev(torn)), dir_next(torn));
    dir_set_prev(dir_in_seg(seg, dir_next(torn)), dir_prev(torn));

    // The free list that remains is self-consistent, so a reachability-only walk of it sees nothing wrong.
    REQUIRE(dir_is_empty(torn));
    REQUIRE(dir_next(torn) < static_cast<int64_t>(stripe.directory.buckets) * DIR_DEPTH);
    REQUIRE(dir_prev(torn) < static_cast<int64_t>(stripe.directory.buckets) * DIR_DEPTH);

    CHECK_FALSE(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// The other half of the same tear: torn after the row is linked into the bucket chain but before dir_assign_data fills it.
// The row belongs to exactly one structure, so membership alone accepts it; probe() would then walk an offset-0 entry.
TEST_CASE("An empty entry linked into a bucket chain fails the attach gate", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol    = &cache_vol;
    disk.hw_sector_size = 512;
    attach_tmpfile_to_stripe(stripe);
    stripe.clear_dir();
    REQUIRE(stripe.shm_directory_is_valid());

    Dir *seg  = stripe.directory.get_segment(0);
    Dir *root = dir_in_seg(seg, 0);
    dir_set_offset(root, 1);
    dir_set_head(root, 1);
    REQUIRE(stripe.shm_directory_is_valid());

    // Pop the head cleanly, the way freelist_pop() does, then link it in without filling it.
    const uint16_t head                  = stripe.directory.header->freelist[0];
    Dir           *e                     = dir_in_seg(seg, head);
    stripe.directory.header->freelist[0] = dir_next(e);
    dir_set_prev(dir_in_seg(seg, dir_next(e)), 0);
    dir_set_next(e, 0);
    dir_set_next(root, head);

    REQUIRE(dir_is_empty(e));
    REQUIRE(stripe.directory.check_segment(0));

    CHECK_FALSE(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// What the flush-failure path actually leans on. A real short write leaves write_pos in range with agg_pos ahead of it, so
// the quiesced-cursor check has to be what rejects the segment -- not the range check, which only a synthetic write_pos
// trips.
TEST_CASE("An unquiesced write cursor fails the attach gate on its own", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol    = &cache_vol;
    disk.hw_sector_size = 512;
    attach_tmpfile_to_stripe(stripe);
    stripe.clear_dir();
    REQUIRE(stripe.shm_directory_is_valid());

    // Every cursor stays inside [start, skip + len], so only agg_pos != write_pos can be the reason.
    stripe.directory.header->agg_pos = stripe.directory.header->write_pos + 512;
    REQUIRE(stripe.directory.header->agg_pos <= stripe.skip + stripe.len);
    REQUIRE(stripe.directory.header->write_pos >= stripe.start);

    CHECK_FALSE(stripe.shm_directory_is_valid());
  }

  unlink_test_segments();
}

// A failed shutdown flush must still write the on-disk directory -- skipping it drops every insert since the last periodic
// sync -- and must leave the in-segment magic alone, since agg_pos != write_pos already fails the next start's attach gate.
TEST_CASE("StripeSM::shutdown syncs the directory when the agg flush fails", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  {
    AggStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;

    auto *file{attach_tmpfile_to_stripe(stripe)};
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));

    disk.hw_sector_size = 512;
    stripe.clear_dir();
    REQUIRE(stripe.directory.header->magic == STRIPE_MAGIC);

    // Only the flush must fail, so keep the AIO path out of it.
    stripe.set_io_not_in_progress();
    stripe.directory.header->dirty = 1;

    // A negative write_pos fails only the aggregation pwrite (EINVAL); the directory write is addressed from skip, so it
    // still lands. Breaking the shared fd instead would fail both.
    stripe.stage_pending_bytes(512);
    stripe.directory.header->write_pos = -1;

    const off_t    write_pos_before = stripe.directory.header->write_pos;
    const uint32_t serial_before    = stripe.directory.header->sync_serial;

    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.shutdown(this_ethread());
    }
    // shutdown() keeps the stripe locked until process exit, and a held mutex cannot be destroyed with the stripe.
    MUTEX_UNTAKE_LOCK(stripe.mutex, this_ethread());

    // Marked like the other two paths that cannot vouch for the directory; the cursor it leaves unquiesced is not durable.
    CHECK(stripe.directory.header->write_pos == write_pos_before);
    CHECK(stripe.directory.header->agg_pos != stripe.directory.header->write_pos);
    CHECK(stripe.directory.header->magic == STRIPE_MAGIC);
    CHECK(stripe_marked_untrusted(0));

    // Pin the slot to the bumped serial: the early return this used to take left the serial alone, so reading the slot it
    // implies would just find what clear_dir() wrote and prove nothing.
    const uint32_t expect_serial = serial_before + 1;
    REQUIRE(stripe.directory.header->sync_serial == expect_serial);

    StripeHeaderFooter on_disk{};
    std::size_t        headers_read{};
    fseek(file, stripe.skip + ((expect_serial & 1) ? stripe.dirlen() : 0), SEEK_SET);
    headers_read = fread(&on_disk, sizeof(on_disk), 1, file);
    REQUIRE(1 == headers_read);

    CHECK(STRIPE_MAGIC == on_disk.magic);
    CHECK(expect_serial == on_disk.sync_serial);
  }

  unlink_test_segments();
}

namespace
{

// Entries recover_data() would clear: in phase, at or past write_pos.
int
count_unflushed_entries(const Stripe &stripe)
{
  int count = 0;
  for (int i = 0; i < stripe.directory.entries(); i++) {
    const Dir *e = &stripe.directory.dir[i];
    if (!dir_is_empty(e) && dir_phase(e) == stripe.directory.header->phase &&
        stripe.vol_offset(e) >= stripe.directory.header->write_pos) {
      ++count;
    }
  }
  return count;
}

} // namespace

// shutdown() must keep the stripe locked, or a late writer's Dir entry outlives its aggregation buffer into the next start.
TEST_CASE("An entry inserted after the shutdown snapshot does not survive the next attach", "[cache][shm]")
{
  // A clean stripe takes shutdown()'s early return, which must keep the lock too.
  const bool dirty = GENERATE(true, false);
  INFO("dirty " << dirty);

  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  disk.hw_sector_size = 512;
  CacheVol cache_vol;
  off_t    snapshot_write_pos{};

  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;
    attach_tmpfile_to_stripe(stripe);
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));

    // Step 1. shutdown
    stripe.clear_dir();
    stripe.set_io_not_in_progress();
    stripe.directory.header->dirty = dirty;

    // A sentinel, as sync_cache_dir_on_shutdown() uses, so the test thread does not hold the lock.
    char     shutdown_sentinel;
    EThread *shutdown_thread = reinterpret_cast<EThread *>(&shutdown_sentinel);
    // Stands in for process exit, even when a REQUIRE unwinds; a held mutex can't be destroyed.
    ts::PostScript release([&]() -> void { MUTEX_UNTAKE_LOCK(stripe.mutex, shutdown_thread); });
    stripe.shutdown(shutdown_thread);
    snapshot_write_pos = stripe.directory.header->write_pos;
    REQUIRE(count_unflushed_entries(stripe) == 0);

    // Step 2. a writer arrives after shutdown
    cache_rsb.write_bytes             = ts::Metrics::Counter::createPtr("unit_test.write.bytes");
    cache_vol.vol_rsb.write_bytes     = ts::Metrics::Counter::createPtr("unit_test.write.bytes");
    cache_rsb.direntries_used         = ts::Metrics::Gauge::createPtr("unit_test.direntries.used");
    cache_vol.vol_rsb.direntries_used = ts::Metrics::Gauge::createPtr("unit_test.direntries.used");

    CacheKey key;
    key.b[0] = 0x1234;
    key.b[1] = 0x5678;

    WaitingVC writer{&stripe};
    writer.key       = key;
    writer.first_key = key;
    writer.set_test_data("yay", 4);
    writer.set_write_len(4);
    writer.set_agg_len(stripe.round_to_approx_size(writer.write_len + writer.header_len + writer.frag_len));

    // Writers try-lock the stripe and retry on a miss.
    {
      MUTEX_TRY_LOCK(lock, stripe.mutex, this_ethread());
      CHECK_FALSE(lock.is_locked());
      // If admitted anyway, finish the write so Step 3 shows the entry it leaves.
      if (lock.is_locked()) {
        stripe.add_writer(&writer);
        stripe.aggWrite(EVENT_NONE, nullptr);
        writer.wait_for_callback();
        REQUIRE(stripe.get_agg_buf_pos() > 0);

        // The writer's callback inserts once its Doc is in the buffer, with no AIO issued yet.
        REQUIRE(stripe.directory.insert(&key, &stripe, &writer.dir) == 1);
        REQUIRE(count_unflushed_entries(stripe) == 1);
      }
    }

    REQUIRE(stripe.directory.header->agg_pos == stripe.directory.header->write_pos);
    CacheShm::mark_clean_shutdown();
  }

  // Step 3. restart and attach the same segment
  CacheShm::release_for_test();
  REQUIRE(enable_shm());
  REQUIRE(CacheShm::mode() == CacheShm::Mode::AttachExisting);

  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));
    REQUIRE(stripe.directory.header->magic == STRIPE_MAGIC);
    REQUIRE(stripe.directory.header->write_pos == snapshot_write_pos);
    REQUIRE(stripe.shm_directory_is_valid());

    CHECK(count_unflushed_entries(stripe) == 0);
  }

  unlink_test_segments();
}

// The turns in which StripeSM cleans the directory start again with each process, so what the last one left has to go first.
TEST_CASE("Attaching a directory removes its stale entries", "[cache][shm]")
{
  unlink_test_segments();
  if (!enable_shm()) {
    WARN("shm unavailable in this environment; skipping");
    unlink_test_segments();
    return;
  }

  CacheDisk disk;
  init_disk(disk);
  disk.hw_sector_size = 512;
  CacheVol cache_vol;
  for (CacheStatsBlock *rsb : {&cache_rsb, &cache_vol.vol_rsb}) {
    rsb->direntries_used = ts::Metrics::Gauge::createPtr("unit_test.direntries.used");
  }

  CacheKey live_key, stale_key;
  live_key.b[0]  = 0x1234;
  live_key.b[1]  = 0x5678;
  stale_key.b[0] = 0x4321;
  stale_key.b[1] = 0x8765;

  // Step 1. a stripe that has just wrapped, with an entry from each of the two passes before
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;
    attach_tmpfile_to_stripe(stripe);
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));
    stripe.clear_dir();

    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    Dir dir;
    dir_clear(&dir);
    dir_set_head(&dir, true);
    dir_set_offset(&dir, 1);
    dir_set_phase(&dir, !stripe.directory.header->phase);
    REQUIRE(stripe.dir_valid(&dir));
    REQUIRE(stripe.directory.insert(&live_key, &stripe, &dir) == 1);
    dir_set_phase(&dir, stripe.directory.header->phase);
    REQUIRE_FALSE(stripe.dir_valid(&dir));
    REQUIRE(stripe.directory.insert(&stale_key, &stripe, &dir) == 1);
    REQUIRE(stripe.directory.entries_used() == 2);
    CacheShm::mark_clean_shutdown();
  }

  // Step 2. restart and attach the same segment
  CacheShm::release_for_test();
  REQUIRE(enable_shm());
  REQUIRE(CacheShm::mode() == CacheShm::Mode::AttachExisting);
  {
    GateStripe stripe{&disk, 10, 0};
    stripe.cache_vol = &cache_vol;
    REQUIRE(CacheShm::is_shm_pointer(stripe.directory.raw_dir));

    // What dir_init_done() needs to register the stripe. One more stripe is expected, so the cache does not open.
    Cache cache;
    cache.cache_read_done            = 1;
    cache.total_nvol                 = 2;
    stripe.cache                     = &cache;
    StripeSM        *registered[1]   = {nullptr};
    StripeSM **const saved_gstripes  = std::exchange(gstripes, registered);
    int const        saved_gnstripes = gnstripes.exchange(0);
    ts::PostScript   restore([&]() -> void {
      gstripes  = saved_gstripes;
      gnstripes = saved_gnstripes;
      });

    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    stripe.init(false);
    REQUIRE(registered[0] == &stripe);

    CHECK(stripe.directory.entries_used() == 1);
    Dir        found;
    const Dir *last_collision = nullptr;
    CHECK(stripe.directory.probe(&live_key, &stripe, &found, &last_collision) == 1);
  }

  unlink_test_segments();
}
