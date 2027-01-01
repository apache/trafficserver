/** @file

  Preservation of documents that would be overwritten by the write head.

  @par License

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

#include "P_CacheDir.h"
#include "P_CacheInternal.h"
#include "PreservationTable.h"

#include "AggregateWriteBuffer.h"
#include "iocore/cache/CacheDefs.h"
#include "Stripe.h"

#include "tsutil/DbgCtl.h"

#include "tscore/ink_assert.h"
#include "tscore/ink_memory.h"
#include "tscore/List.h"

#include <cinttypes>
#include <cstring>
#include <limits>

namespace
{

DbgCtl dbg_ctl_cache_evac{"cache_evac"};

} // namespace

PreservationTable::PreservationTable(off_t size) : evacuate_size{static_cast<int>(size / EVACUATION_BUCKET_SIZE) + 2}
{
  static_assert(MAX_STRIPE_SIZE / EVACUATION_BUCKET_SIZE + 2 <= std::numeric_limits<decltype(evacuate_size)>::max());
  ink_assert(size > 0);
  int evac_len   = this->evacuate_size * sizeof(DLL<EvacuationBlock>);
  this->evacuate = static_cast<DLL<EvacuationBlock> *>(ats_malloc(evac_len));
  memset(static_cast<void *>(this->evacuate), 0, evac_len);
}

PreservationTable::~PreservationTable()
{
  ats_free(this->evacuate);
  this->evacuate = nullptr;
}

PreservationTable::PreservationTable(PreservationTable &&that)
{
  this->evacuate_size = that.evacuate_size;
  this->evacuate      = that.evacuate;
  that.evacuate_size  = 0;
  that.evacuate       = nullptr;
}

PreservationTable &
PreservationTable::operator=(PreservationTable &&that)
{
  this->evacuate_size = that.evacuate_size;
  this->evacuate      = that.evacuate;
  that.evacuate_size  = 0;
  that.evacuate       = nullptr;
  return *this;
}

EvacuationBlock *
PreservationTable::find(Dir const &dir) const
{
  auto bucket{dir_evac_bucket(&dir)};
  if (this->evac_bucket_valid(bucket)) {
    return this->find(dir, bucket);
  } else {
    return nullptr;
  }
}

void
PreservationTable::force_evacuate_head(Dir const *evac_dir, int pinned)
{
  auto bucket = dir_evac_bucket(evac_dir);
  if (!evac_bucket_valid(bucket)) {
    DDbg(dbg_ctl_cache_evac, "dir_evac_bucket out of bounds, skipping evacuate: %" PRId64 "(%d), %" PRId64 " , %d", bucket,
         evacuate_size, dir_offset(evac_dir), dir_phase(evac_dir));
    return;
  }

  // build an evacuation block for the object
  EvacuationBlock *b = this->find(*evac_dir);
  // if we have already started evacuating this document, its too late
  // to evacuate the head...bad luck
  if (b && b->f.done) {
    return;
  }

  if (!b) {
    b      = new_EvacuationBlock();
    b->dir = *evac_dir;
    DDbg(dbg_ctl_cache_evac, "force: %" PRId64 ", %d", dir_offset(evac_dir), dir_phase(evac_dir));
    evacuate[bucket].push(b);
  }
  b->f.pinned        = pinned;
  b->f.evacuate_head = 1;
  b->evac_frags.key.clear(); // ensure that the block gets evacuated no matter what
  b->readers = 0;            // ensure that the block does not disappear
}

int
PreservationTable::acquire(Dir const &dir, CacheKey const &key)
{
  int bucket = dir_evac_bucket(&dir);
  if (EvacuationBlock * b{this->find(dir, bucket)}; nullptr != b) {
    if (b->readers) {
      ++b->readers;
    }
    return 0;
  }
  // we don't actually need to preserve this block as it is already in
  // memory, but this is easier, and evacuations are rare
  EvacuationBlock *b = new_EvacuationBlock();
  b->readers         = 1;
  b->dir             = dir;
  b->evac_frags.key  = key;
  this->evacuate[bucket].push(b);
  return 1;
}

void
PreservationTable::release(Dir const &dir)
{
  int bucket = dir_evac_bucket(&dir);
  if (EvacuationBlock * b{this->find(dir, bucket)}; nullptr != b) {
    if (b->readers && !--b->readers) {
      this->evacuate[bucket].remove(b);
      free_EvacuationBlock(b);
    }
  }
}

void
PreservationTable::periodic_scan(Stripe *stripe)
{
  cleanup(stripe);
  scan_for_pinned_documents(stripe);
  if (stripe->directory.header->write_pos == stripe->start) {
    stripe->scan_pos = stripe->start;
  }
  stripe->scan_pos += stripe->len / PIN_SCAN_EVERY;
}

void
PreservationTable::scan_for_pinned_documents(Stripe const *stripe)
{
  if (cache_config_permit_pinning) {
    // we can't evacuate anything between header->write_pos and
    // header->write_pos + AGG_SIZE.
    //
    // These count CACHE_BLOCK_SIZE blocks, which pass INT_MAX at 1 TiB.
    off_t ps = stripe->offset_to_vol_offset(stripe->directory.header->write_pos + AGG_SIZE);
    off_t pe =
      stripe->offset_to_vol_offset(stripe->directory.header->write_pos + 2 * EVACUATION_SIZE + (stripe->len / PIN_SCAN_EVERY));
    off_t vol_end_offset    = stripe->offset_to_vol_offset(stripe->len + stripe->skip);
    bool  before_end_of_vol = pe < vol_end_offset;
    DDbg(dbg_ctl_cache_evac, "scan %" PRId64 " %" PRId64, static_cast<int64_t>(ps), static_cast<int64_t>(pe));
    for (int64_t i = 0; i < stripe->directory.entries(); i++) {
      // is it a valid pinned object?
      if (!dir_is_empty(&stripe->directory.dir[i]) && dir_pinned(&stripe->directory.dir[i]) &&
          dir_head(&stripe->directory.dir[i])) {
        // select objects only within this PIN_SCAN region
        int64_t o = dir_offset(&stripe->directory.dir[i]);
        if (dir_phase(&stripe->directory.dir[i]) == stripe->directory.header->phase) {
          if (before_end_of_vol || o >= (pe - vol_end_offset)) {
            continue;
          }
        } else {
          if (o < ps || o >= pe) {
            continue;
          }
        }
        force_evacuate_head(&stripe->directory.dir[i], 1);
      }
    }
  }
}

void
PreservationTable::cleanup(Stripe const *stripe)
{
  int64_t eo = ((stripe->directory.header->write_pos - stripe->start) / CACHE_BLOCK_SIZE) + 1;
  int64_t e  = dir_offset_evac_bucket(eo);
  int64_t sx = e - (evacuate_size / PIN_SCAN_EVERY) - 1;
  int64_t s  = sx;
  int     i;

  if (e > evacuate_size) {
    e = evacuate_size;
  }
  if (sx < 0) {
    s = 0;
  }
  for (i = s; i < e; i++) {
    remove_finished_blocks(stripe, i);
  }

  // if we have wrapped, handle the end bit
  if (sx <= 0) {
    s = evacuate_size + sx - 2;
    if (s < 0) {
      s = 0;
    }
    for (i = s; i < evacuate_size; i++) {
      remove_finished_blocks(stripe, i);
    }
  }
}

inline void
PreservationTable::remove_finished_blocks(Stripe const *stripe, int bucket)
{
  EvacuationBlock *b = evac_bucket_valid(bucket) ? evacuate[bucket].head : nullptr;
  while (b) {
    if (b->f.done && ((stripe->directory.header->phase != dir_phase(&b->dir) &&
                       stripe->directory.header->write_pos > stripe->vol_offset(&b->dir)) ||
                      (stripe->directory.header->phase == dir_phase(&b->dir) &&
                       stripe->directory.header->write_pos <= stripe->vol_offset(&b->dir)))) {
      EvacuationBlock *x = b;
      DDbg(dbg_ctl_cache_evac, "evacuate cleanup free %X offset %" PRId64, b->evac_frags.key.slice32(0), dir_offset(&b->dir));
      b = b->link.next;
      evacuate[bucket].remove(x);
      free_EvacuationBlock(x);
      continue;
    }
    b = b->link.next;
  }
}

EvacuationBlock *
PreservationTable::find(Dir const &dir, int bucket) const
{
  EvacuationBlock *b{this->evacuate[bucket].head};
  while (b && (dir_offset(&b->dir) != dir_offset(&dir))) {
    b = b->link.next;
  }
  return b;
}
