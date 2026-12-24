/** @file

  Unit tests for what StripeSM::evacuateDocReadDone does with a document it read from disk.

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

#include "../CacheEvacuateDocVC.h"
#include "../P_CacheDir.h"
#include "../P_CacheInternal.h"

#include <cerrno>
#include <cstring>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr bool EVACUATED = true;  ///< The document is copied to the write position.
constexpr bool DROPPED   = false; ///< The document is left where it is, to be overwritten.

constexpr int READ_SIZE = 8192; ///< Bytes read, the approximate size in the directory entry.
constexpr int READ_OK   = READ_SIZE;

struct EvacuateCase {
  char const *description;  ///< What the case exercises.
  int         aio_result;   ///< What the read returned: a byte count or a negative errno.
  uint32_t    len;          ///< Doc::len in the buffer.
  uint32_t    hlen;         ///< Doc::hlen in the buffer.
  bool        is_evacuated; ///< Whether the document is evacuated.
};

EvacuateCase const CASES[] = {
  {"a good document",                       READ_OK,       5000,            100,         EVACUATED},
  {"a document that fills the read",        READ_OK,       READ_SIZE,       100,         EVACUATED},
  {"a header that fills the document",      READ_OK,       5000,            4928,        EVACUATED},
  {"an old document left by a failed read", -EIO,          5000,            100,         DROPPED  },
  {"a short read",                          READ_SIZE / 2, 5000,            100,         DROPPED  },
  {"no room for the Doc itself",            READ_OK,       sizeof(Doc) - 1, 0,           DROPPED  },
  {"longer than the read",                  READ_OK,       READ_SIZE + 1,   100,         DROPPED  },
  {"a length that is negative as an int",   READ_OK,       0xFFFFFF00u,     100,         DROPPED  },
  {"a header longer than the document",     READ_OK,       5000,            4929,        DROPPED  },
  {"a header length that wraps",            READ_OK,       5000,            0xFFFFFFF0u, DROPPED  },
};
static_assert(sizeof(Doc) == 72, "The header lengths above assume this size.");

/** Runs every case on a stripe of a started cache, then stops the event loop. */
class EvacuateReadTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(CacheProcessor::IsCacheEnabled() == CacheInitState::INITIALIZED);
    REQUIRE(gnstripes >= 1);

    StripeSM *stripe = gstripes[0];
    MUTEX_TRY_LOCK(lock, stripe->mutex, this_ethread());
    if (!lock.is_locked()) {
      CONT_SCHED_LOCK_RETRY(this);
      return EVENT_DONE;
    }

    // GENERATE would rerun the whole test case, and a process can start the cache only once.
    for (auto const &test : CASES) {
      run(stripe, test);
    }

    stripe->clear_dir();
    test_done();
    delete this;
    return EVENT_DONE;
  }

private:
  void
  run(StripeSM *stripe, EvacuateCase const &test)
  {
    CAPTURE(test.description, test.aio_result, test.len, test.hlen);
    REQUIRE(!stripe->is_io_in_progress());

    // A head from the last time round the stripe, just ahead of the write position. The stripe keeps the evacuation
    // block of a dropped document, so each case has an offset of its own.
    CryptoHash first_key;
    rand_CacheKey(&first_key);
    Dir   dir;
    off_t offset = stripe->directory.header->write_pos + EVACUATION_SIZE / 2 + _next_offset;
    dir_set_tag(&dir, first_key.slice32(2));
    dir_set_offset(&dir, stripe->offset_to_vol_offset(offset));
    dir_set_phase(&dir, !stripe->directory.header->phase);
    dir_set_head(&dir, true);
    dir_set_approx_size(&dir, READ_SIZE);
    REQUIRE(dir_approx_size(&dir) == READ_SIZE);
    REQUIRE(stripe->directory.insert(&first_key, stripe, &dir));

    stripe->force_evacuate_head(&dir, 0);
    EvacuationBlock *block = stripe->get_preserved_dirs().find(dir);
    REQUIRE(block != nullptr);
    block->f.done = 1;

    // The state evac_range() leaves while the read is outstanding.
    stripe->doc_evacuator                = new_DocEvacuator(READ_SIZE, stripe);
    stripe->doc_evacuator->overwrite_dir = block->dir;
    stripe->io.aiocb.aio_fildes          = stripe->fd;
    stripe->io.aiocb.aio_offset          = offset;
    stripe->io.aiocb.aio_nbytes          = READ_SIZE;
    stripe->io.aio_result                = test.aio_result;

    Doc *doc = reinterpret_cast<Doc *>(stripe->doc_evacuator->buf->data());
    memset(static_cast<void *>(doc), 0, READ_SIZE);
    doc->magic     = DOC_MAGIC;
    doc->len       = test.len;
    doc->hlen      = test.hlen;
    doc->doc_type  = CACHE_FRAG_TYPE_NONE;
    doc->first_key = first_key;
    doc->key       = first_key;

    int const     pos_before     = stripe->get_agg_buf_pos();
    int64_t const copied_before  = ts::Metrics::Counter::load(cache_rsb.gc_frags_evacuated);
    off_t const   write_position = stripe->directory.header->write_pos + pos_before;

    stripe->evacuateDocReadDone(AIO_EVENT_DONE, nullptr);

    Dir        found;
    const Dir *last_collision = nullptr;
    REQUIRE(stripe->directory.probe(&first_key, stripe, &found, &last_collision));
    CHECK(stripe->vol_offset(&found) == (test.is_evacuated ? write_position : offset));
    CHECK(ts::Metrics::Counter::load(cache_rsb.gc_frags_evacuated) - copied_before == (test.is_evacuated ? 1 : 0));
    CHECK(stripe->get_agg_buf_pos() - pos_before ==
          (test.is_evacuated ? static_cast<int>(stripe->round_to_approx_size(test.len)) : 0));
    CHECK(stripe->get_pending_writers().head == nullptr);
    CHECK(!stripe->is_io_in_progress());
    stripe->directory.remove(&first_key, stripe, &found);
    _next_offset += READ_SIZE;
  }

  off_t _next_offset = 0; ///< Where the next case puts its document, from the first case's.
};
} // namespace

TEST_CASE("Evacuation drops a document it could not read or whose lengths are wrong")
{
  init_cache(0);

  EvacuateReadTest *init = new EvacuateReadTest;

  this_ethread()->schedule_imm(init);
  this_thread()->execute();
}
