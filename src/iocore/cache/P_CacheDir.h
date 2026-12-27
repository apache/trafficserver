/** @file

  A brief file description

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

#pragma once

#include "P_CacheHttp.h"
#include "iocore/cache/CacheDefs.h"
#include "iocore/eventsystem/Continuation.h"
#include "iocore/aio/AIO.h"
#include "tscore/Version.h"
#include "tscore/hugepages.h"

#include <ts/ats_probe.h>

#include <cstdint>
#include <ctime>
#include <utility>

class Stripe;
class StripeSM;
struct InterimCacheVol;
struct CacheVC;
class CacheEvacuateDocVC;

/*
  Directory layout
*/

// Constants

#define DIR_TAG_WIDTH         12
#define DIR_MASK_TAG(_t)      ((_t) & ((1 << DIR_TAG_WIDTH) - 1))
#define SIZEOF_DIR            10
#define ESTIMATED_OBJECT_SIZE 8000

#define MAX_DIR_SEGMENTS        (32 * (1 << 16))
#define DIR_DEPTH               4
#define MAX_ENTRIES_PER_SEGMENT (1 << 16)
#define MAX_BUCKETS_PER_SEGMENT (MAX_ENTRIES_PER_SEGMENT / DIR_DEPTH)
#define DIR_SIZE_WIDTH          6
#define DIR_BLOCK_SIZES         4
#define DIR_BLOCK_SHIFT(_i)     (3 * (_i))
#define DIR_BLOCK_SIZE(_i)      (CACHE_BLOCK_SIZE << DIR_BLOCK_SHIFT(_i))
#define DIR_SIZE_WITH_BLOCK(_i) ((1 << DIR_SIZE_WIDTH) * DIR_BLOCK_SIZE(_i))
#define DIR_OFFSET_BITS         40
#define DIR_OFFSET_MAX          ((((off_t)1) << DIR_OFFSET_BITS) - 1)

#define DO_NOT_REMOVE_THIS 0

// Debugging Options

// #define DO_CHECK_DIR_FAST
// #define DO_CHECK_DIR

// Macros

#ifdef DO_CHECK_DIR
#define CHECK_DIR(_d) ink_assert(_d->check())
#else
#define CHECK_DIR(_d) ((void)0)
#endif

#define dir_assign(_e, _x)   \
  do {                       \
    (_e)->w[0] = (_x)->w[0]; \
    (_e)->w[1] = (_x)->w[1]; \
    (_e)->w[2] = (_x)->w[2]; \
    (_e)->w[3] = (_x)->w[3]; \
    (_e)->w[4] = (_x)->w[4]; \
  } while (0)
#define dir_assign_data(_e, _x)         \
  do {                                  \
    unsigned short next = dir_next(_e); \
    dir_assign(_e, _x);                 \
    dir_set_next(_e, next);             \
  } while (0)
#define dir_is_empty(_e) (!dir_offset(_e))
#define dir_clear(_e) \
  do {                \
    (_e)->w[0] = 0;   \
    (_e)->w[1] = 0;   \
    (_e)->w[2] = 0;   \
    (_e)->w[3] = 0;   \
    (_e)->w[4] = 0;   \
  } while (0)
#define dir_clean(_e) dir_set_offset(_e, 0)

// OpenDir

#define OPEN_DIR_BUCKETS 256

struct EvacuationBlock;

// Cache Directory

// INTERNAL: do not access these members directly, use the
// accessors below (e.g. dir_offset, dir_set_offset).
// These structures are stored in memory 2 byte aligned.
// The accessors prevent unaligned memory access which
// is often either less efficient or unsupported depending
// on the processor.
struct Dir {
#if DO_NOT_REMOVE_THIS
  // THE BIT-FIELD INTERPRETATION OF THIS STRUCT WHICH HAS TO
  // USE MACROS TO PREVENT UNALIGNED LOADS
  // bits are numbered from lowest in u16 to highest
  // always index as u16 to avoid byte order issues
  unsigned int offset      : 24; // (0,1:0-7) 16M * 512 = 8GB
  unsigned int big         : 2;  // (1:8-9) 512 << (3 * big)
  unsigned int size        : 6;  // (1:10-15) 6**2 = 64, 64*512 = 32768 .. 64*256=16MB
  unsigned int tag         : 12; // (2:0-11) 2048 / 8 entries/bucket = .4%
  unsigned int phase       : 1;  // (2:12)
  unsigned int head        : 1;  // (2:13) first segment in a document
  unsigned int pinned      : 1;  // (2:14)
  unsigned int token       : 1;  // (2:15)
  unsigned int next        : 16; // (3)
  unsigned int offset_high : 16; // 8GB * 65k = 0.5PB (4)
#else
  uint16_t w[5];
  Dir() { dir_clear(this); }
#endif
};

#define dir_offset(_e) \
  ((int64_t)(((uint64_t)(_e)->w[0]) | (((uint64_t)((_e)->w[1] & 0xFF)) << 16) | (((uint64_t)(_e)->w[4]) << 24)))
#define dir_set_offset(_e, _o)                                              \
  do {                                                                      \
    (_e)->w[0] = (uint16_t)_o;                                              \
    (_e)->w[1] = (uint16_t)((((_o) >> 16) & 0xFF) | ((_e)->w[1] & 0xFF00)); \
    (_e)->w[4] = (uint16_t)((_o) >> 24);                                    \
  } while (0)
#define dir_bit(_e, _w, _b)         ((uint32_t)(((_e)->w[_w] >> (_b)) & 1))
#define dir_set_bit(_e, _w, _b, _v) (_e)->w[_w] = (uint16_t)(((_e)->w[_w] & ~(1 << (_b))) | (((_v) ? 1 : 0) << (_b)))
#define dir_big(_e)                 ((uint32_t)((((_e)->w[1]) >> 8) & 0x3))
#define dir_set_big(_e, _v)         (_e)->w[1] = (uint16_t)(((_e)->w[1] & 0xFCFF) | (((uint16_t)(_v)) & 0x3) << 8)
#define dir_size(_e)                ((uint32_t)(((_e)->w[1]) >> 10))
#define dir_set_size(_e, _v)        (_e)->w[1] = (uint16_t)(((_e)->w[1] & ((1 << 10) - 1)) | ((_v) << 10))
#define dir_set_approx_size(_e, _s)                     \
  do {                                                  \
    if ((_s) <= DIR_SIZE_WITH_BLOCK(0)) {               \
      dir_set_big(_e, 0);                               \
      dir_set_size(_e, ((_s) - 1) / DIR_BLOCK_SIZE(0)); \
    } else if ((_s) <= DIR_SIZE_WITH_BLOCK(1)) {        \
      dir_set_big(_e, 1);                               \
      dir_set_size(_e, ((_s) - 1) / DIR_BLOCK_SIZE(1)); \
    } else if ((_s) <= DIR_SIZE_WITH_BLOCK(2)) {        \
      dir_set_big(_e, 2);                               \
      dir_set_size(_e, ((_s) - 1) / DIR_BLOCK_SIZE(2)); \
    } else {                                            \
      dir_set_big(_e, 3);                               \
      dir_set_size(_e, ((_s) - 1) / DIR_BLOCK_SIZE(3)); \
    }                                                   \
  } while (0)
#define dir_approx_size(_e) ((dir_size(_e) + 1) * DIR_BLOCK_SIZE(dir_big(_e)))
#define round_to_approx_dir_size(_s)      \
  (_s <= DIR_SIZE_WITH_BLOCK(0) ?         \
     ROUND_TO(_s, DIR_BLOCK_SIZE(0)) :    \
     (_s <= DIR_SIZE_WITH_BLOCK(1) ?      \
        ROUND_TO(_s, DIR_BLOCK_SIZE(1)) : \
        (_s <= DIR_SIZE_WITH_BLOCK(2) ? ROUND_TO(_s, DIR_BLOCK_SIZE(2)) : ROUND_TO(_s, DIR_BLOCK_SIZE(3)))))
#define dir_tag(_e) ((uint32_t)((_e)->w[2] & ((1 << DIR_TAG_WIDTH) - 1)))
#define dir_set_tag(_e, _t) \
  (_e)->w[2] = (uint16_t)(((_e)->w[2] & ~((1 << DIR_TAG_WIDTH) - 1)) | ((_t) & ((1 << DIR_TAG_WIDTH) - 1)))
#define dir_phase(_e)          dir_bit(_e, 2, 12)
#define dir_set_phase(_e, _v)  dir_set_bit(_e, 2, 12, _v)
#define dir_head(_e)           dir_bit(_e, 2, 13)
#define dir_set_head(_e, _v)   dir_set_bit(_e, 2, 13, _v)
#define dir_pinned(_e)         dir_bit(_e, 2, 14)
#define dir_set_pinned(_e, _v) dir_set_bit(_e, 2, 14, _v)
// Bit 2:15 is unused.
#define dir_next(_e)         (_e)->w[3]
#define dir_set_next(_e, _o) (_e)->w[3] = (uint16_t)(_o)
#define dir_prev(_e)         (_e)->w[2]
#define dir_set_prev(_e, _o) (_e)->w[2] = (uint16_t)(_o)

/// Whether two entries name the same place in the stripe, in the same cycle.
inline bool
dir_is_same_place(Dir const *a, Dir const *b)
{
  return dir_offset(a) == dir_offset(b) && dir_phase(a) == dir_phase(b);
}

// INKqa11166 - Cache can not store 2 HTTP alternates simultaneously.
// To allow this, move the vector from the CacheVC to the OpenDirEntry.
// Each CacheVC now maintains a pointer to this vector. Adding/Deleting
// alternates from this vector is done under the StripeSM::lock. The alternate
// is deleted/inserted into the vector just before writing the vector disk
// (CacheVC::updateVector).
LINK_FORWARD_DECLARATION(CacheVC, opendir_link) // forward declaration
struct OpenDirEntry {
  DLL<CacheVC, Link_CacheVC_opendir_link> writers; // list of all the current writers
  CacheHTTPInfoVector                     vector;  // Vector for the http document. Each writer
                                                   // maintains a pointer to this vector and
                                                   // writes it down to disk.
  CacheKey single_doc_key;                         // Key for the resident alternate.
  Dir      single_doc_dir;                         // Directory for the resident alternate
  Dir      first_dir;                              // Dir for the vector. If empty, a new dir is
                                                   // inserted, otherwise this dir is overwritten
  Dir      moved_from;                             // Where the head was that was moved last, if any was since
  Dir      moved_to;                               // there are writers, and where it is now.
  uint16_t num_writers;                            // num of current writers
  uint16_t max_writers;                            // max number of simultaneous writers allowed
  bool     dont_update_directory;                  // if set, the first_dir is not updated.
  bool     move_resident_alt;                      // if set, single_doc_dir is inserted.
  bool     reading_vec;                            // somebody is currently reading the vector
  bool     writing_vec;                            // somebody is currently writing the vector

  LINK(OpenDirEntry, link);

  bool
  has_multiple_writers()
  {
    return num_writers > 1;
  }

  /// Follow a head that evacuation has moved. A writer can already have replaced that one, or have yet to read it.
  void head_moved(Dir const &from, Dir const &to);

  /// Where a head that was read is now, as it can be moved before the writer that read it has the stripe lock again.
  Dir const &current(Dir const &dir) const;
};

struct OpenDir {
  DLL<OpenDirEntry> bucket[OPEN_DIR_BUCKETS];

  int           open_write(CacheVC *c, int allow_if_writers, int max_writers);
  int           close_write(CacheVC *c);
  OpenDirEntry *open_read(const CryptoHash *key) const;
};

/** Writes the directories of its stripes to disk, one stripe after another.
 *
 * Copying a large directory takes long enough to stall every user of its stripe, so the stripe is locked for one segment
 * at a time. The copy then mixes segments of different ages under a header from the start of the sync. Recovery copes:
 * under that header, an entry for data written since then is not valid, as if the crash had come before the write.
 */
struct CacheSync : public Continuation {
  int         stripe_index = 0;
  int         next_segment = -1; ///< Segment to copy to @c buf next. Negative until the stripe's sync starts.
  char       *buf          = nullptr;
  size_t      buflen       = 0;
  bool        buf_huge     = false;
  off_t       writepos     = 0;
  AIOCallback io;
  Event      *trigger    = nullptr;
  ink_hrtime  start_time = 0;

  std::vector<int> stripe_indices;
  int              current_index{0};

  int  mainEvent(int event, Event *e);
  void aio_write(int fd, char *b, int n, off_t o);

  CacheSync() : Continuation(new_ProxyMutex()) { SET_HANDLER(&CacheSync::mainEvent); }

  ~CacheSync()
  {
    if (buf) {
      if (buf_huge) {
        ats_free_hugepage(buf, buflen);
      } else {
        ats_free(buf);
      }
    }
  }
};

struct StripeHeaderFooter {
  unsigned int      magic;
  ts::VersionNumber version;
  time_t            create_time;
  off_t             write_pos;
  off_t             last_write_pos;
  off_t             agg_pos;
  uint32_t          generation; // token generation (vary), this cannot be 0
  uint32_t          phase;
  uint32_t          cycle;
  uint32_t          sync_serial;
  uint32_t          write_serial;
  uint32_t          dirty;
  uint32_t          sector_size;
  uint32_t          unused; // pad out to 8 byte boundary
  uint16_t          freelist[1];
};

class Directory
{
public:
  char               *raw_dir{nullptr};
  Dir                *dir{};
  StripeHeaderFooter *header{};
  StripeHeaderFooter *footer{};
  int                 segments{};
  off_t               buckets{};
  size_t              raw_dir_size{0};     // size of raw_dir allocation (for freeing hugepages)
  bool                raw_dir_huge{false}; // true if raw_dir was allocated with hugepages

  /* Total number of dir entries.
   */
  int entries() const;

  /* Returns the first dir in segment @a s.
   */
  const Dir *get_segment(int s) const;
  Dir       *get_segment(int s);

  /* Returns entry @a i, counting across all segments.
   */
  const Dir *get_entry(int64_t i) const;
  Dir       *get_entry(int64_t i);

  /* Longest chain a bucket can legitimately hold.
   *
   * init_segment() frees rows 1..DIR_DEPTH-1 of every bucket onto the segment free list and never row 0, so one
   * chain holds at most every free entry of the segment plus its own head. Past it the chain is corrupt, though not
   * necessarily looping: a link into another bucket's row 0 stays acyclic, so repairs confirm with bucket_loop_fix().
   */
  int max_bucket_depth() const;

  int  probe(const CacheKey *, const StripeSM *, Dir *, const Dir **) const;
  int  insert(const CacheKey *key, StripeSM *stripe, const Dir *to_part);
  int  overwrite(const CacheKey *key, StripeSM *stripe, const Dir *to_part, const Dir *overwrite, bool must_overwrite = true);
  int  remove(const CacheKey *key, StripeSM *stripe, const Dir *del);
  void free_entry(Dir *e, int s);
  int  check() const;
  /// check() for one segment, so a caller already walking segments need not stream the whole directory a second time.
  int check_segment(int s) const;
  /// Copies all but the segments to the same places in @a buf, which holds @c raw_dir_size bytes.
  void copy_frame_to(char *buf) const;
  /** Copies segment @a s to its place in @a buf, along with the head of its free list.
   *
   * The free list head is in the header, but is only good with the segment as it was at the same moment. So call this after
   * copy_frame_to(), which copies the heads of that time.
   */
  void     copy_segment_to(char *buf, int s) const;
  void     cleanup(StripeSM *stripe);
  void     clear_range(off_t start, off_t end, StripeSM *stripe);
  uint64_t entries_used();
  int      bucket_length(const Dir *b, int s) const;
  int      freelist_length(int s);
  void     clean_segment(int s, StripeSM *stripe);
  /// @a stripe owns the used-entry gauges to debit; null when the caller is itself counting for them.
  void init_segment(int s, Stripe *stripe);
  int  bucket_loop_fix(const Dir *start_dir, int s, Stripe *stripe);
  Dir *delete_entry(Dir *e, Dir *p, int s);

  /* Whether every non-head row of segment @a s is on at most one list, a bucket chain or the free list, with no list
   * looping, leaving the segment or linking to a head row.
   *
   * Cleanup depends on this. A bucket chain that runs into the free list is acyclic, so the bounded walks never trip,
   * yet deleting those entries pushes them back onto the same free list and loops it.
   */
  bool segment_links_valid(int s) const;
  /// Wipes every segment that fails segment_links_valid() or has an entry with an offset above @a max_offset, the offset
  /// of the last block of the stripe. Returns how many. Recovery only, like clear_range().
  int clear_corrupt_segments(off_t max_offset);

private:
  bool segment_offsets_valid(int s, off_t max_offset) const;
  void unlink_from_freelist(Dir *e, int s);
  /// Counted over the segment's rows: the chains are corrupt wherever this is used.
  int segment_entries_used(int s) const;
};

// Global Functions

int  dir_lookaside_probe(const CacheKey *key, StripeSM *stripe, Dir *result, EvacuationBlock **eblock);
int  dir_lookaside_insert(const EvacuationBlock *b, StripeSM *stripe, const Dir *to);
int  dir_lookaside_fixup(const CacheKey *key, StripeSM *stripe);
void dir_lookaside_cleanup(StripeSM *stripe);
void dir_lookaside_remove(const CacheKey *key, StripeSM *stripe);
void dir_sync_init();
void sync_cache_dir_on_shutdown();

// Inline Functions

// Each of the segment-walking helpers below comes as a const/non-const pair so that a reader holding a const Dir *
// cannot silently launder it into a writable one. The non-const overload delegates and casts back, which is safe
// because its argument was writable to begin with.

inline const Dir *
dir_in_seg(const Dir *s, int64_t i)
{
  return reinterpret_cast<const Dir *>(reinterpret_cast<const char *>(s) + (SIZEOF_DIR * i));
}

inline Dir *
dir_in_seg(Dir *s, int64_t i)
{
  return const_cast<Dir *>(dir_in_seg(static_cast<const Dir *>(s), i));
}

inline bool
dir_compare_tag(const Dir *e, const CacheKey *key)
{
  return (dir_tag(e) == DIR_MASK_TAG(key->slice32(2)));
}

inline const Dir *
dir_from_offset(int64_t i, const Dir *seg)
{
#if DIR_DEPTH < 5
  if (!i) {
    return nullptr;
  }
  return dir_in_seg(seg, i);
#else
  i = i + ((i - 1) / (DIR_DEPTH - 1));
  return dir_in_seg(seg, i);
#endif
}

inline Dir *
dir_from_offset(int64_t i, Dir *seg)
{
  return const_cast<Dir *>(dir_from_offset(i, static_cast<const Dir *>(seg)));
}

inline const Dir *
next_dir(const Dir *d, const Dir *seg)
{
  int i = dir_next(d);
  return dir_from_offset(i, seg);
}

inline Dir *
next_dir(Dir *d, Dir *seg)
{
  return const_cast<Dir *>(next_dir(static_cast<const Dir *>(d), static_cast<const Dir *>(seg)));
}

inline int64_t
dir_to_offset(const Dir *d, const Dir *seg)
{
#if DIR_DEPTH < 5
  return (reinterpret_cast<const char *>(d) - reinterpret_cast<const char *>(seg)) / SIZEOF_DIR;
#else
  int64_t i = static_cast<int64_t>((reinterpret_cast<const char *>(d) - reinterpret_cast<const char *>(seg)) / SIZEOF_DIR);
  i         = i - (i / DIR_DEPTH);
  return i;
#endif
}

inline const Dir *
dir_bucket(int64_t b, const Dir *seg)
{
  return dir_in_seg(seg, b * DIR_DEPTH);
}

inline Dir *
dir_bucket(int64_t b, Dir *seg)
{
  return const_cast<Dir *>(dir_bucket(b, static_cast<const Dir *>(seg)));
}

inline const Dir *
dir_bucket_row(const Dir *b, int64_t i)
{
  return dir_in_seg(b, i);
}

inline Dir *
dir_bucket_row(Dir *b, int64_t i)
{
  return const_cast<Dir *>(dir_bucket_row(static_cast<const Dir *>(b), i));
}

inline int
Directory::entries() const
{
  return this->buckets * DIR_DEPTH * this->segments;
}

inline const Dir *
Directory::get_segment(int s) const
{
  return reinterpret_cast<const Dir *>((reinterpret_cast<const char *>(this->dir)) + (s * this->buckets) * DIR_DEPTH * SIZEOF_DIR);
}

inline Dir *
Directory::get_segment(int s)
{
  return const_cast<Dir *>(std::as_const(*this).get_segment(s));
}

inline const Dir *
Directory::get_entry(int64_t i) const
{
  return dir_in_seg(static_cast<const Dir *>(this->dir), i);
}

inline Dir *
Directory::get_entry(int64_t i)
{
  return const_cast<Dir *>(std::as_const(*this).get_entry(i));
}

inline int
Directory::max_bucket_depth() const
{
  return (DIR_DEPTH - 1) * this->buckets + 1;
}

inline void
Directory::unlink_from_freelist(Dir *e, int s)
{
  Dir *seg = this->get_segment(s);
  Dir *p   = dir_from_offset(dir_prev(e), seg);
  if (p) {
    dir_set_next(p, dir_next(e));
  } else {
    this->header->freelist[s] = dir_next(e);
  }
  Dir *n = dir_from_offset(dir_next(e), seg);
  if (n) {
    dir_set_prev(n, dir_prev(e));
  }
}

inline Dir *
Directory::delete_entry(Dir *e, Dir *p, int s)
{
  Dir *seg            = this->get_segment(s);
  int  no             = dir_next(e);
  this->header->dirty = 1;
  if (p) {
    unsigned int fo = this->header->freelist[s];
    unsigned int eo = dir_to_offset(e, seg);
    dir_clear(e);
    dir_set_next(p, no);
    dir_set_next(e, fo);
    if (fo) {
      dir_set_prev(dir_from_offset(fo, seg), eo);
    }
    this->header->freelist[s] = eo;
  } else {
    Dir *n = next_dir(e, seg);
    if (n) {
      // "Shuffle" here means that we're copying the second entry's data to the head entry's location, and removing the second entry
      // - because the head entry can't be moved.
      ATS_PROBE3(cache_dir_shuffle, s, dir_to_offset(e, seg), dir_to_offset(n, seg));
      dir_assign(e, n);
      this->delete_entry(n, e, s);
      return e;
    } else {
      dir_clear(e);
      return nullptr;
    }
  }
  return dir_from_offset(no, seg);
}
