/** @file

    Checks that stale directory entries are removed before they look valid again.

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

#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstring>
#include <random>
#include <unordered_map>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr off_t MB = 1 << 20;

/** A stripe whose write position the test moves, with a record of what was written where.

  The writes go through agg_wrap() and aggWriteDone(), but nothing is written to disk.
 */
class WrittenStripe : public StripeSM
{
public:
  /// What the directory holds, by comparison with the record.
  struct Census {
    int64_t live        = 0; ///< Valid entries for documents not yet overwritten.
    int64_t stale       = 0; ///< Entries for overwritten documents, which are not valid.
    int64_t resurrected = 0; ///< Entries for overwritten documents that look valid.
  };

  WrittenStripe(CacheDisk *disk, off_t size, int avg_obj_size, CacheVol *vol)
    : StripeSM{disk, size / STORE_BLOCK_SIZE, 0, avg_obj_size}
  {
    cache_vol = vol;
    this->_clear_init(STORE_BLOCK_SIZE);
    this->set_io_not_in_progress();
  }

  off_t
  data_size() const
  {
    return skip + len - start;
  }

  /// Write @a docs documents that take @a nbytes in all, as one aggregated write.
  void
  write(int nbytes, int docs)
  {
    SCOPED_MUTEX_LOCK(lock, mutex, this_ethread());
    StripeHeaderFooter *header = directory.header;

    if (header->write_pos + nbytes > skip + len) {
      _moved += skip + len - header->write_pos;
      this->agg_wrap();
    }

    // Writers insert their entries while the documents are in the buffer.
    _write_buffer.seek(nbytes);
    int const doc_size = nbytes / docs / CACHE_BLOCK_SIZE * CACHE_BLOCK_SIZE;
    int       inserted = 0;
    for (int i = 0; i < docs; ++i) {
      off_t const pos = header->write_pos + static_cast<off_t>(i) * doc_size;
      CacheKey    key;
      key.b[0] = _random();
      key.b[1] = _random();
      Dir dir;
      dir_clear(&dir);
      dir_set_offset(&dir, this->offset_to_vol_offset(pos));
      dir_set_phase(&dir, header->phase);
      dir_set_head(&dir, true);
      dir_set_approx_size(&dir, doc_size);
      inserted                   += directory.insert(&key, this, &dir);
      _written[dir_offset(&dir)]  = _moved + i * static_cast<off_t>(doc_size);
    }

    REQUIRE(inserted == docs);

    header->agg_pos     = header->write_pos + nbytes;
    io.aiocb.aio_fildes = 0;
    io.aiocb.aio_nbytes = nbytes;
    io.aio_result       = nbytes;
    this->aggWriteDone(AIO_EVENT_DONE, nullptr);
    _moved += nbytes;
  }

  /// How far the write position has moved in all, in passes of the stripe.
  double
  passes() const
  {
    return static_cast<double>(_moved) / data_size();
  }

  Census
  census()
  {
    Census found;
    for (int64_t i = 0; i < directory.entries(); ++i) {
      Dir const *e = directory.get_entry(i);
      if (dir_is_empty(e)) {
        continue;
      }
      if (!this->dir_valid(e)) {
        ++found.stale;
      } else if (this->is_live(_written.at(dir_offset(e)))) {
        ++found.live;
      } else {
        ++found.resurrected;
      }
    }
    return found;
  }

  /// How many documents have not been overwritten.
  int64_t
  live_documents() const
  {
    return std::count_if(_written.begin(), _written.end(), [this](auto const &doc) { return this->is_live(doc.second); });
  }

  /// Take over the directory and the record of @a other as a new process does after a clean shutdown.
  void
  restart_from(WrittenStripe const &other)
  {
    memcpy(directory.raw_dir, other.directory.raw_dir, this->dirlen());
    _written = other._written;
    _moved   = other._moved;
    _random  = other._random;
    scan_pos = directory.header->write_pos;

    SCOPED_MUTEX_LOCK(lock, mutex, this_ethread());
    directory.cleanup(this);
  }

private:
  bool
  is_live(off_t written_at) const
  {
    return _moved - written_at <= this->data_size();
  }

  std::unordered_map<int64_t, off_t> _written;  ///< For each directory offset, the value of _moved when it was last written.
  off_t                              _moved{0}; ///< Bytes the write position has moved, with the space skipped at each wrap.
  std::mt19937_64                    _random{12345};
};

struct PassCase {
  char const *description;  ///< What the case exercises.
  off_t       size;         ///< Size of the stripe in bytes.
  int         avg_obj_size; ///< Decides how many entries the directory has.
  int         min_write;    ///< Smallest aggregated write in bytes.
  int         max_write;    ///< Largest aggregated write in bytes.
  double      restart;      ///< Passes between restarts, or 0 for none.
  double      max_stale;    ///< Most stale entries to allow at any time, as a share of the documents that fit.
};

/// Any number of stale entries, for stripes with too few segments to spread the cleaning over a pass.
constexpr double ANY = 2.0;
} // namespace

TEST_CASE("Stale directory entries are removed before they look valid again", "[cache][dir]")
{
  auto const test = GENERATE(values<PassCase>({
    {"many segments",                  512 * MB, 1000, 1 * MB,   AGG_SIZE, 0,   0.65},
    {"many segments, full writes",     512 * MB, 1000, AGG_SIZE, AGG_SIZE, 0,   0.65},
    {"many segments, restarts",        512 * MB, 1000, 1 * MB,   AGG_SIZE, 0.7, 0.75},
    {"one segment",                    128 * MB, 8000, 64 << 10, AGG_SIZE, 0,   ANY },
    {"one segment, restarts",          128 * MB, 8000, 64 << 10, AGG_SIZE, 0.7, ANY },
    {"stripe smaller than the margin", 12 * MB,  8000, 64 << 10, 1 * MB,   0,   ANY },
  }));
  CAPTURE(test.description);

  CacheDisk disk;
  init_disk(disk);
  CacheVol cache_vol;
  for (CacheStatsBlock *rsb : {&cache_rsb, &cache_vol.vol_rsb}) {
    rsb->direntries_used = ts::Metrics::Gauge::createPtr("unit_test.direntries.used");
    rsb->directory_wrap  = ts::Metrics::Counter::createPtr("unit_test.wrap_count");
  }

  constexpr double PASSES = 3.5; // an entry goes stale in the second and could come back in the third
  auto             stripe = std::make_unique<WrittenStripe>(&disk, test.size, test.avg_obj_size, &cache_vol);
  // A quarter of the entries are for live documents, so there is always room and only cleaning removes entries.
  double const    docs_per_byte = 0.25 * stripe->directory.entries() / stripe->data_size();
  double const    capacity      = 0.25 * stripe->directory.entries();
  double          next_restart  = test.restart;
  double          next_check    = 0;
  int64_t         most_stale    = 0;
  std::mt19937_64 random{678};

  while (stripe->passes() < PASSES) {
    int const nbytes =
      std::uniform_int_distribution<int>(test.min_write, test.max_write)(random) / STORE_BLOCK_SIZE * STORE_BLOCK_SIZE;
    stripe->write(nbytes, std::max(1, static_cast<int>(nbytes * docs_per_byte)));

    if (test.restart > 0 && stripe->passes() >= next_restart) {
      auto next = std::make_unique<WrittenStripe>(&disk, test.size, test.avg_obj_size, &cache_vol);
      next->restart_from(*stripe);
      stripe        = std::move(next);
      next_restart += test.restart;
      CHECK(stripe->census().stale == 0);
    }

    // An entry that comes back stays for the rest of the pass, so there is no need to look after every write.
    if (stripe->passes() >= next_check) {
      next_check += 0.1;
      CAPTURE(stripe->passes());
      auto const found = stripe->census();
      REQUIRE(found.resurrected == 0);
      REQUIRE(found.live == stripe->live_documents());
      most_stale = std::max(most_stale, found.stale);
    }
  }
  CAPTURE(most_stale, capacity);
  CHECK(most_stale <= test.max_stale * capacity);
  CHECK(stripe->directory.header->cycle >= 3);
}
