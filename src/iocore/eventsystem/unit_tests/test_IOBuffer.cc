/** @file

  Catch based unit tests for IOBuffer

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

#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <catch2/interfaces/catch_interfaces_config.hpp>

#include "tscore/Layout.h"

#include "iocore/eventsystem/EventSystem.h"
#include "records/RecordsConfig.h"

#include "iocore/utils/diags.i"

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#define TEST_THREADS 1

TEST_CASE("MIOBuffer", "[iocore]")
{
  SECTION("new_MIOBuffer 100 times")
  {
    int64_t read_avail_len1 = 0;
    int64_t read_avail_len2 = 0;

    for (unsigned i = 0; i < 100; ++i) {
      MIOBuffer      *b1       = new_MIOBuffer(BUFFER_SIZE_INDEX_512);
      int64_t         len1     = b1->write_avail();
      IOBufferReader *b1reader = b1->alloc_reader();
      b1->fill(len1);
      read_avail_len1 += b1reader->read_avail();

      MIOBuffer      *b2       = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
      int64_t         len2     = b2->write_avail();
      IOBufferReader *b2reader = b2->alloc_reader();
      b2->fill(len2);
      read_avail_len2 += b2reader->read_avail();

      free_MIOBuffer(b2);
      free_MIOBuffer(b1);
    }

    CHECK(read_avail_len1 == 100 * BUFFER_SIZE_FOR_INDEX(BUFFER_SIZE_INDEX_512));
    CHECK(read_avail_len2 == 100 * BUFFER_SIZE_FOR_INDEX(BUFFER_SIZE_INDEX_4K));
  }

  SECTION("write")
  {
    MIOBuffer           *miob   = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
    IOBufferReader      *miob_r = miob->alloc_reader();
    const IOBufferBlock *block  = miob->first_write_block();

    SECTION("initial state")
    {
      CHECK(miob->size_index == BUFFER_SIZE_INDEX_4K);
      CHECK(miob->water_mark == 0);
      CHECK(miob->first_write_block() != nullptr);
      CHECK(miob->block_size() == 4096);
      CHECK(miob->block_write_avail() == 4096);
      CHECK(miob->current_write_avail() == 4096);
      CHECK(miob->write_avail() == 4096);

      CHECK(miob->max_read_avail() == 0);
      CHECK(miob_r->read_avail() == 0);
    }

    SECTION("write(const void *rbuf, int64_t nbytes)")
    {
      SECTION("1K")
      {
        uint8_t buf[1024];
        memset(buf, 0xAA, sizeof(buf));

        int64_t written = miob->write(buf, sizeof(buf));

        REQUIRE(written == sizeof(buf));

        CHECK(miob->block_size() == 4096);
        CHECK(miob->block_write_avail() == 3072);
        CHECK(miob->current_write_avail() == 3072);
        CHECK(miob->write_avail() == 3072);

        CHECK(miob->first_write_block() == block);

        CHECK(miob->max_read_avail() == sizeof(buf));
        CHECK(miob_r->read_avail() == sizeof(buf));
      }

      SECTION("4K")
      {
        uint8_t buf[4096];
        memset(buf, 0xAA, sizeof(buf));

        int64_t written = miob->write(buf, sizeof(buf));

        REQUIRE(written == sizeof(buf));

        CHECK(miob->block_size() == 4096);
        CHECK(miob->block_write_avail() == 0);
        CHECK(miob->current_write_avail() == 0);
        CHECK(miob->write_avail() == 0);

        CHECK(miob->first_write_block() == block);

        CHECK(miob->max_read_avail() == sizeof(buf));
        CHECK(miob_r->read_avail() == sizeof(buf));
      }

      SECTION("5K")
      {
        uint8_t buf[5120];
        memset(buf, 0xAA, sizeof(buf));

        int64_t written = miob->write(buf, sizeof(buf));

        REQUIRE(written == sizeof(buf));

        CHECK(miob->block_size() == 4096);
        CHECK(miob->block_write_avail() == 3072);
        CHECK(miob->current_write_avail() == 3072);
        CHECK(miob->write_avail() == 3072);

        CHECK(miob->first_write_block() != block);

        CHECK(miob->max_read_avail() == sizeof(buf));
        CHECK(miob_r->read_avail() == sizeof(buf));
      }

      SECTION("8K")
      {
        uint8_t buf[8192];
        memset(buf, 0xAA, sizeof(buf));

        int64_t written = miob->write(buf, sizeof(buf));

        REQUIRE(written == sizeof(buf));

        CHECK(miob->block_size() == 4096);
        CHECK(miob->block_write_avail() == 0);
        CHECK(miob->current_write_avail() == 0);
        CHECK(miob->write_avail() == 0);

        CHECK(miob->first_write_block() != block);

        CHECK(miob->max_read_avail() == sizeof(buf));
        CHECK(miob_r->read_avail() == sizeof(buf));
      }
    }

    free_MIOBuffer(miob);
  }

  SECTION("write_avail")
  {
    MIOBuffer      *miob   = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
    IOBufferReader *miob_r = miob->alloc_reader();
    uint8_t         buf[8192];
    memset(buf, 0xAA, sizeof(buf));

    // initial state
    CHECK(miob->block_size() == 4096);
    CHECK(miob->current_write_avail() == 4096);
    CHECK(miob->write_avail() == 4096);

    SECTION("water_mark == 0 (default)")
    {
      REQUIRE(miob->water_mark == 0);

      // fill half of the current buffer
      miob->write(buf, 2048);
      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 2048);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == false);
      CHECK(miob->write_avail() == 2048); ///< should have no side effect

      // fill all of the current buffer
      miob->write(buf, 2048);
      CHECK(miob->max_read_avail() == 4096);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 0); ///< should have no side effect

      // consume half of the data
      miob_r->consume(2048);
      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 0); ///< should have no side effect

      // consume all of the data
      miob_r->consume(2048);
      CHECK(miob->max_read_avail() == 0);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 4096); ///< should have a side effect: add a new block

      CHECK(miob->max_read_avail() == 0);
      CHECK(miob->current_write_avail() == 4096);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == false);
      CHECK(miob->write_avail() == 4096); ///< should have no side effect
    }

    SECTION("water_mark == half of block size")
    {
      miob->water_mark = 2048;
      REQUIRE(miob->water_mark * 2 == miob->block_size());

      // fill half of the current buffer
      miob->write(buf, 2048);
      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 2048);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 6144); ///< should have a side effect: add a new block

      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 6144);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == false);
      CHECK(miob->write_avail() == 6144); ///< should have no side effect

      // fill all of the current buffer
      miob->write(buf, 6144);
      CHECK(miob->max_read_avail() == 8192);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 0); ///< should have no side effect

      // consume half of the data
      miob_r->consume(4096);
      CHECK(miob->max_read_avail() == 4096);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 0); ///< should have no side effect

      // consume all of the data
      miob_r->consume(4096);
      CHECK(miob->max_read_avail() == 0);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 4096); ///< should have a side effect: add a new block

      CHECK(miob->max_read_avail() == 0);
      CHECK(miob->current_write_avail() == 4096);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == false);
      CHECK(miob->write_avail() == 4096); ///< should have no side effect
    }

    SECTION("water_mark == block_size()")
    {
      miob->water_mark = 4096;
      REQUIRE(miob->water_mark == miob->block_size());

      // fill half of the current buffer
      miob->write(buf, 2048);
      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 2048);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 6144); ///< should have a side effect: add a new block

      CHECK(miob->max_read_avail() == 2048);
      CHECK(miob->current_write_avail() == 6144);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == false);
      CHECK(miob->write_avail() == 6144); ///< should have no side effect

      // fill all of the current buffer
      miob->write(buf, 6144);
      CHECK(miob->max_read_avail() == 8192);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == true);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 0); ///< should have no side effect

      // consume half of the data
      miob_r->consume(4096);
      CHECK(miob->max_read_avail() == 4096);
      CHECK(miob->current_write_avail() == 0);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 4096); ///< should have a side effect: add a new block
      IOBufferBlock *tail = miob->_writer->next.get();
      CHECK(tail != nullptr);

      CHECK(miob->max_read_avail() == 4096);
      CHECK(miob->current_write_avail() == 4096);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 4096);       ///< should have no side effect
      CHECK(tail == miob->_writer->next.get()); ///< the tail block should not be changed

      // consume all of the data
      miob_r->consume(4096);
      CHECK(miob->max_read_avail() == 0);
      CHECK(miob->current_write_avail() == 4096);
      CHECK(miob->high_water() == false);
      CHECK(miob->current_low_water() == true);
      CHECK(miob->write_avail() == 4096);       ///< should have no side effect
      CHECK(tail == miob->_writer->next.get()); ///< the tail block should not be changed
    }

    free_MIOBuffer(miob);
  }
}

TEST_CASE("MIOBuffer accessors on a writerless buffer", "[iocore]")
{
  // After dealloc(), MIOBuffer::_writer is null and first_write_block()
  // returns nullptr.  The chain accessors must mirror the null-safe
  // behaviour that buf() already provides instead of dereferencing the
  // missing block.
  MIOBuffer *miob = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  miob->dealloc();

  REQUIRE(miob->first_write_block() == nullptr);
  CHECK(miob->buf() == nullptr);
  CHECK(miob->buf_end() == nullptr);
  CHECK(miob->start() == nullptr);
  CHECK(miob->end() == nullptr);

  free_MIOBuffer(miob);
}

TEST_CASE("MIOBufferAccessor::reader_for(IOBufferReader *) with a null reader", "[iocore]")
{
  MIOBuffer      *miob   = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  IOBufferReader *reader = miob->alloc_reader();

  SECTION("clears an accessor that has a reader")
  {
    MIOBufferAccessor accessor;
    accessor.reader_for(reader);
    REQUIRE(accessor.reader() == reader);
    REQUIRE(accessor.writer() == miob);

    accessor.reader_for(static_cast<IOBufferReader *>(nullptr));
    CHECK(accessor.reader() == nullptr);
    CHECK(accessor.writer() == nullptr);
  }

  SECTION("leaves an empty accessor empty")
  {
    MIOBufferAccessor accessor;
    accessor.reader_for(static_cast<IOBufferReader *>(nullptr));
    CHECK(accessor.reader() == nullptr);
    CHECK(accessor.writer() == nullptr);
  }

  SECTION("clears a VIO's reader")
  {
    VIO vio(VIO::WRITE);
    vio.set_reader(reader);
    REQUIRE(vio.get_reader() == reader);

    vio.set_reader(nullptr);
    CHECK(vio.get_reader() == nullptr);
    CHECK(vio.get_writer() == nullptr);
  }

  free_MIOBuffer(miob);
}

TEST_CASE("IOBufferBlock::set clamps _end to block storage", "[iocore]")
{
  // IOBufferBlock::set must not let _end land beyond _buf_end when the
  // caller passes a length larger than the underlying block.  Otherwise
  // read_avail() reports more bytes than the block actually holds and
  // any subsequent copy reads out-of-bounds memory.
  Ptr<IOBufferData>  data{new_IOBufferData(BUFFER_SIZE_INDEX_512)};
  Ptr<IOBufferBlock> block{new_IOBufferBlock()};

  const int64_t block_sz = data->block_size();

  SECTION("len within the block")
  {
    block->set(data.get(), block_sz / 2, 0);
    CHECK(block->read_avail() == block_sz / 2);
    CHECK(block->end() <= block->buf_end());
  }

  SECTION("len exactly equal to the block")
  {
    block->set(data.get(), block_sz, 0);
    CHECK(block->read_avail() == block_sz);
    CHECK(block->end() == block->buf_end());
  }

  SECTION("len larger than the block is clamped")
  {
    block->set(data.get(), block_sz * 4, 0);
    CHECK(block->read_avail() == block_sz);
    CHECK(block->end() == block->buf_end());
  }

  SECTION("non-zero offset is honoured by the clamp")
  {
    const int64_t offset = block_sz / 4;
    block->set(data.get(), block_sz, offset);
    CHECK(block->read_avail() == block_sz - offset);
    CHECK(block->end() == block->buf_end());
  }

  SECTION("offset beyond the block produces an empty slice")
  {
    block->set(data.get(), block_sz, block_sz * 2);
    CHECK(block->read_avail() == 0);
    CHECK(block->start() == block->buf_end());
    CHECK(block->end() == block->buf_end());
  }

  SECTION("offset exactly at the block end produces an empty slice")
  {
    block->set(data.get(), block_sz, block_sz);
    CHECK(block->read_avail() == 0);
    CHECK(block->start() == block->buf_end());
    CHECK(block->end() == block->buf_end());
  }

  SECTION("negative offset is treated as zero")
  {
    block->set(data.get(), block_sz, -32);
    CHECK(block->read_avail() == block_sz);
    CHECK(block->start() == block->buf());
    CHECK(block->end() == block->buf_end());
  }

  SECTION("negative len is treated as zero")
  {
    block->set(data.get(), -10, 0);
    CHECK(block->read_avail() == 0);
    CHECK(block->start() == block->end());
  }
}

TEST_CASE("block size parser", "[iocore]")
{
  int  chunk_sizes[DEFAULT_BUFFER_SIZES] = {0};
  auto reset                             = [&]() {
    for (auto &s : chunk_sizes) {
      s = 0;
    }
  };

  REQUIRE(parse_buffer_chunk_sizes("1 2,3, 4", chunk_sizes));
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_128] == 1);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256] == 2);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_512] == 3);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_1K] == 4);
  reset();

  REQUIRE(parse_buffer_chunk_sizes("256k:1", chunk_sizes));
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256K] == 1);
  reset();
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256K] == 0);

  REQUIRE(parse_buffer_chunk_sizes("1M:1 256k:2,256:5 2M:10", chunk_sizes));
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_1M] == 1);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256K] == 2);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256] == 5);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_2M] == 10);
  reset();

  REQUIRE(parse_buffer_chunk_sizes("2M:1 256k:2", chunk_sizes));
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_2M] == 1);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_256K] == 2);
  reset();

  // leaving out the index token will just move to the next spot
  REQUIRE(parse_buffer_chunk_sizes("1M:1 2", chunk_sizes));
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_1M] == 1);
  REQUIRE(chunk_sizes[TS_IOBUFFER_SIZE_INDEX_2M] == 2);

  // test can't go past the end
  REQUIRE(parse_buffer_chunk_sizes("1M:1 2 3", chunk_sizes) == false);

  // bad index token
  REQUIRE(parse_buffer_chunk_sizes("bob:1 2 3", chunk_sizes) == false);
}

namespace
{
constexpr int64_t CACHE_BYTES = 512 * 1024;

int64_t
expected_high(int64_t size_index)
{
  return std::min<int64_t>(CACHE_BYTES / BUFFER_SIZE_FOR_INDEX(size_index), 512);
}

int
cached_total(Thread *t)
{
  int total = 0;
  for (auto const &l : t->ioBufCache) {
    total += l.allocated;
  }
  return total;
}

#if TS_USE_ALLOCATOR_METRICS
ts::Metrics::AtomicType *
inuse_metric(int64_t size_index)
{
  ts::Metrics::IdType id;
  std::string const   name = "proxy.process.allocator.inuse.ioBufAllocator[" + std::to_string(size_index) + "]";
  return ts::Metrics::Gauge::lookup(name, &id);
}
#endif
} // namespace

TEST_CASE("IOBuffer per-thread block cache", "[iocore][iobuffer]")
{
  Thread *t = this_thread();
  REQUIRE(t != nullptr);
  init_iobuf_thread_cache(CACHE_BYTES);
  iobuf_thread_cache_drain(t->ioBufCache);

  SECTION("cached sizes trim to the low watermark on overflow")
  {
    for (int64_t idx = IOBUF_THREAD_CACHE_FIRST_INDEX; idx <= IOBUF_THREAD_CACHE_LAST_INDEX; ++idx) {
      IOBufferThreadCache &l    = t->ioBufCache[idx - IOBUF_THREAD_CACHE_FIRST_INDEX];
      int64_t const        high = expected_high(idx);
#if TS_USE_ALLOCATOR_METRICS
      auto *inuse = inuse_metric(idx);
      REQUIRE(inuse != nullptr);
      int64_t const baseline = inuse->load();
#endif

      std::vector<IOBufferData *> blocks;
      for (int64_t i = 0; i <= high; ++i) {
        blocks.push_back(new_IOBufferData(idx, MEMALIGNED));
      }
      for (int64_t i = 0; i < high; ++i) {
        blocks[i]->free();
      }
      CHECK(l.allocated == high);

      // One past the high watermark trims back to a quarter of it.
      blocks[high]->free();
      CHECK(l.allocated == high / 4);

      // A block allocated on this thread comes from its cache.
      IOBufferData *d = new_IOBufferData(idx, MEMALIGNED);
      CHECK(l.allocated == high / 4 - 1);
      d->free();
      CHECK(l.allocated == high / 4);

#if TS_USE_ALLOCATOR_METRICS
      CHECK(inuse->load() == baseline);
#endif
    }
  }

  SECTION("other sizes bypass the cache")
  {
    for (int64_t idx : {BUFFER_SIZE_INDEX_2K, BUFFER_SIZE_INDEX_64K}) {
      new_IOBufferData(idx, MEMALIGNED)->free();
    }
    CHECK(cached_total(t) == 0);
  }

  SECTION("a zero budget disables the cache")
  {
    init_iobuf_thread_cache(0);
    new_IOBufferData(BUFFER_SIZE_INDEX_4K, MEMALIGNED)->free();
    CHECK(cached_total(t) == 0);
  }

  SECTION("drain empties every cache")
  {
    for (int64_t idx = IOBUF_THREAD_CACHE_FIRST_INDEX; idx <= IOBUF_THREAD_CACHE_LAST_INDEX; ++idx) {
      new_IOBufferData(idx, MEMALIGNED)->free();
    }
    CHECK(cached_total(t) == IOBUF_THREAD_CACHE_CLASSES);
    iobuf_thread_cache_drain(t->ioBufCache);
    CHECK(cached_total(t) == 0);
  }

  iobuf_thread_cache_drain(t->ioBufCache);
  init_iobuf_thread_cache(CACHE_BYTES);
}

TEST_CASE("new_MIOBuffer works on a thread that the event system doesn't know", "[iocore]")
{
  bool has_no_current_thread = false;
  bool can_write             = false;

  // A plain std::thread has no Thread, so this_thread() is null there.
  std::thread plain_thread([&] {
    has_no_current_thread = this_thread() == nullptr;
    MIOBuffer *buffer     = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);

    can_write = buffer->write_avail() > 0;
    free_MIOBuffer(buffer);
  });

  plain_thread.join();
  CHECK(has_no_current_thread);
  CHECK(can_write);
}

struct EventProcessorListener : Catch::EventListenerBase {
  using EventListenerBase::EventListenerBase;

  void
  testRunStarting(Catch::TestRunInfo const & /* testRunInfo ATS_UNUSED */) override
  {
    Layout::create();
    init_diags("", nullptr);
    RecProcessInit();

    LibRecordsConfigInit();

    ink_event_system_init(EVENT_SYSTEM_MODULE_PUBLIC_VERSION);
    eventProcessor.start(TEST_THREADS);

    EThread *main_thread = new EThread;
    main_thread->set_specific();
  }
};

CATCH_REGISTER_LISTENER(EventProcessorListener);
