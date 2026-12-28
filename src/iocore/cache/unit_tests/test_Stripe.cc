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

#include "main.h"
#include "test_doubles.h"

#include "../P_CacheInternal.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

struct AddWriterBranchTest {
  int  initial_buffer_size{};
  int  agg_len{};
  int  header_len{};
  int  write_len{};
  int  readers{};
  bool result{};
};

std::array<AddWriterBranchTest, 32> add_writer_branch_test_cases = {
  {
   {0, 0, 0, 0, 0, true},
   {0, 0, 0, 0, 1, true},
   {0, 0, 0, 1, 0, true},
   {0, 0, 0, 1, 1, true},
   {0, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 0, false},
   {0, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 1, false},
   {0, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 0, false},
   {0, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 1, false},
   {0, AGG_SIZE + 1, 0, 0, 0, false},
   {0, AGG_SIZE + 1, 0, 0, 1, false},
   {0, AGG_SIZE + 1, 0, 1, 0, false},
   {0, AGG_SIZE + 1, 0, 1, 1, false},
   {0, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 0, false},
   {0, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 1, false},
   {0, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 0, false},
   {0, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, 0, 0, 0, true},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, 0, 0, 1, true},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, 0, 1, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, 0, 1, 1, true},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, 0, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, 0, 0, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, 0, 0, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, 0, 1, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, 0, 1, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 0, 1, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 0, false},
   {AGG_SIZE + cache_config_agg_write_backlog, AGG_SIZE + 1, MAX_FRAG_SIZE + 1 - sizeof(Doc), 1, 1, false},
   }
};

// We can't return a stripe from this function because the copy
// and move constructors are deleted.
static std::FILE *
init_stripe_for_writing(StripeSM &stripe, StripeHeaderFooter &header, CacheVol &cache_vol)
{
  stripe.cache_vol                             = &cache_vol;
  cache_rsb.write_bytes                        = ts::Metrics::Counter::createPtr("unit_test.write.bytes");
  stripe.cache_vol->vol_rsb.write_bytes        = ts::Metrics::Counter::createPtr("unit_test.write.bytes");
  cache_rsb.gc_frags_evacuated                 = ts::Metrics::Counter::createPtr("unit_test.gc.frags.evacuated");
  stripe.cache_vol->vol_rsb.gc_frags_evacuated = ts::Metrics::Counter::createPtr("unit_test.gc.frags.evacuated");

  stripe.sector_size = 256;

  // This is the minimum value for header.write_pos. Offsets are calculated
  // based on the distance of the write_pos from this point. If we ever move
  // the write head before the start of the stripe data section, we will
  // underflow offset calculations and end up in big trouble.
  header.write_pos        = stripe.start;
  header.agg_pos          = 1;
  header.phase            = 0;
  stripe.directory.header = &header;
  return attach_tmpfile_to_stripe(stripe);
}

TEST_CASE("The behavior of StripeSM::add_writer.")
{
  FakeVC    vc;
  CacheDisk disk;
  init_disk(disk);
  StripeSM stripe{&disk, 10, 0};

  SECTION("Branch tests.")
  {
    AddWriterBranchTest test_parameters = GENERATE(from_range(add_writer_branch_test_cases));
    INFO("Initial buffer size: " << test_parameters.initial_buffer_size);
    INFO("VC agg_len: " << test_parameters.agg_len);
    INFO("VC header length: " << test_parameters.header_len);
    INFO("VC write length: " << test_parameters.write_len);
    INFO("VC readers: " << test_parameters.readers);
    INFO("Expected result: " << (test_parameters.result ? "true" : "false"));
    vc.set_agg_len(AGG_SIZE);
    for (int pending = 0; pending <= test_parameters.initial_buffer_size; pending += AGG_SIZE) {
      stripe.add_writer(&vc);
    }
    vc.set_agg_len(test_parameters.agg_len);
    vc.set_write_len(test_parameters.write_len);
    vc.set_header_len(test_parameters.header_len);
    vc.set_readers(test_parameters.readers);
    bool result = stripe.add_writer(&vc);
    CHECK(test_parameters.result == result);
  }

  SECTION("Boundary cases.")
  {
    SECTION("agg_len")
    {
      vc.set_agg_len(AGG_SIZE);
      bool result = stripe.add_writer(&vc);
      CHECK(true == result);
    }

    SECTION("header_len")
    {
      vc.set_header_len(MAX_FRAG_SIZE - sizeof(Doc));
      bool result = stripe.add_writer(&vc);
      CHECK(true == result);
    }

    SECTION("initial pending bytes")
    {
      vc.set_agg_len(1);
      for (int pending = 0; pending < AGG_SIZE + cache_config_agg_write_backlog; pending += 1) {
        stripe.add_writer(&vc);
      }
      bool result = stripe.add_writer(&vc);
      CHECK(true == result);
    }
  }
}

// This test case demonstrates how to set up a StripeSM and make
// a call to aggWrite without causing memory errors. It uses a
// tmpfile for the StripeSM to write to.
TEST_CASE("aggWrite behavior with f.evacuator unset")
{
  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header;
  CacheVol           cache_vol;
  auto              *file{init_stripe_for_writing(stripe, header, cache_vol)};
  WaitingVC          vc{&stripe};
  DiskWritesGuard    guard{stripe};
  char const        *source = "yay";
  vc.set_test_data(source, 4);
  vc.set_write_len(4);
  vc.set_agg_len(stripe.round_to_approx_size(vc.write_len + vc.header_len + vc.frag_len));
  stripe.add_writer(&vc);

  SECTION("Given the aggregation buffer is only partially full and no sync, "
          "when we call aggWrite, "
          "then nothing should be written to disk.")
  {
    header.agg_pos = 0;
    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.aggWrite(EVENT_NONE, 0);
    }
    vc.wait_for_callback();
    CHECK(0 == header.agg_pos);
  }

  SECTION("Given the aggregation buffer is partially full, sync is set, "
          "and checksums are enabled, "
          "when we schedule aggWrite with a VC buffer containing 'yay', ")
  {
    cache_config_enable_checksum = true;
    vc.f.sync                    = 1;
    vc.f.use_first_key           = 1;
    vc.write_serial              = 1;
    header.write_serial          = 10;
    int document_offset          = header.write_pos;
    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.aggWrite(EVENT_NONE, 0);
    }
    vc.wait_for_callback();

    SECTION("then some bytes should be written to disk")
    {
      CHECK(0 < header.agg_pos);
    }

    Doc doc;

    std::size_t documents_read{};
    {
      // Other threads are still alive and may interact with the
      // cache periodically, so we should always grab the lock
      // whenever we interact with the underlying file.
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      fseek(file, document_offset, SEEK_SET);
      documents_read = fread(&doc, sizeof(Doc), 1, file);
    }
    REQUIRE(1 == documents_read);

    // An incorrect magic value would indicate that the document is corrupt.
    REQUIRE(DOC_MAGIC == doc.magic);

    SECTION("then the document should be single fragment.")
    {
      CHECK(doc.single_fragment());
    }

    SECTION("then the document header length should be 0.")
    {
      CHECK(0 == doc.hlen);
    }

    SECTION("then the document length should be sizeof(Doc) + 4.")
    {
      CHECK(sizeof(Doc) + 4 == doc.len);
    }

    SECTION("then the document checksum should be correct.")
    {
      std::uint32_t expected = 'y' + 'a' + 'y' + '\0';
      CHECK(expected == doc.checksum);
    }

    SECTION("then the document data should contain 'yay'.")
    {
      std::size_t data_buffers_read{};
      char       *data = new char[doc.data_len()];
      {
        SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
        fseek(file, document_offset + doc.prefix_len(), SEEK_SET);
        data_buffers_read = fread(data, doc.data_len(), 1, file);
      }
      REQUIRE(1 == data_buffers_read);
      INFO("buffer content is \"" << data << "\"");
      CHECK(0 == strncmp("yay", data, 3));
      delete[] data;
    }

    cache_config_enable_checksum = false;
  }
}

namespace
{
/// Makes the copy of a writer on an event thread, as the event loop is needed to try again for a busy stripe lock.
class Copier : public Continuation
{
public:
  explicit Copier(CacheVC &vc) : Continuation(new_ProxyMutex()), _vc(vc) { SET_HANDLER(&Copier::copy); }

  void
  run_and_wait()
  {
    eventProcessor.schedule_imm(this, ET_CALL);
    while (!_is_done) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

private:
  int
  copy(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
  {
    _vc.copy_to_write_buffer();
    _is_done = true;
    return EVENT_DONE;
  }

  CacheVC          &_vc;
  std::atomic<bool> _is_done{false};
};

constexpr bool LOCK_IS_BUSY    = true;  ///< Another thread has the stripe lock when the last copy is finished.
constexpr bool LOCK_IS_FREE    = false; ///< Nothing has the stripe lock then.
constexpr bool HAS_CHECKSUM    = true;  ///< Checksums are enabled.
constexpr bool HAS_NO_CHECKSUM = false; ///< Checksums are not enabled.

constexpr bool WAITS         = true;  ///< A disk write is in progress when the writer comes.
constexpr bool DOES_NOT_WAIT = false; ///< No disk write is in progress then.

struct CopyCase {
  char const *description;  ///< What the case exercises.
  int         last;         ///< The writer that is the last to copy its data.
  bool        is_lock_busy; ///< Whether the stripe lock is busy when it has.
  bool        has_checksum; ///< Whether checksums are enabled.
};
} // namespace

TEST_CASE("The disk write starts once the last writer has copied its data")
{
  auto const test = GENERATE(values<CopyCase>({
    {"in the order of the documents", 1, LOCK_IS_FREE, HAS_NO_CHECKSUM},
    {"in another order",              0, LOCK_IS_FREE, HAS_NO_CHECKSUM},
    {"with checksums",                1, LOCK_IS_FREE, HAS_CHECKSUM   },
    {"while the stripe is busy",      1, LOCK_IS_BUSY, HAS_NO_CHECKSUM},
  }));
  CAPTURE(test.description);

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header;
  CacheVol           cache_vol;
  auto              *file{init_stripe_for_writing(stripe, header, cache_vol)};
  cache_rsb.stripe_lock_contention         = ts::Metrics::Counter::createPtr("unit_test.stripe.lock_contention");
  cache_vol.vol_rsb.stripe_lock_contention = cache_rsb.stripe_lock_contention;
  cache_config_enable_checksum             = test.has_checksum;
  header.sync_serial = header.write_serial = 10;

  constexpr int         WRITERS       = 3;
  constexpr int         SYNC_WRITER   = 2; // Makes a buffer that is not full go to disk.
  constexpr char const *DATA[WRITERS] = {"one", "two", "syn"};
  WaitingVC             vcs[WRITERS]  = {&stripe, &stripe, &stripe};
  DiskWritesGuard       guard{stripe};
  off_t const           position = header.write_pos;
  for (int i = 0; i < WRITERS; ++i) {
    vcs[i].set_test_data(DATA[i], 4);
    vcs[i].set_write_len(4);
    vcs[i].set_agg_len(stripe.round_to_approx_size(4 + sizeof(Doc)));
    vcs[i].f.sync = vcs[i].f.use_first_key = i == SYNC_WRITER;
    vcs[i].mutex                           = stripe.mutex; // So that aggWrite() takes each for its caller, which copies its own.
    REQUIRE(stripe.add_writer(&vcs[i]));
  }
  {
    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    CHECK(stripe.aggWrite(EVENT_CALL, nullptr) == EVENT_RETURN);
    CHECK(!stripe.is_io_in_progress());
  }
  CHECK(vcs[0].agg_doc != nullptr);
  CHECK(vcs[1].agg_doc != nullptr);
  CHECK(vcs[SYNC_WRITER].agg_doc == nullptr);

  Copier{vcs[1 - test.last]}.run_and_wait();
  {
    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    CHECK(!stripe.is_io_in_progress());
    CHECK(header.write_pos == position);
    if (test.is_lock_busy) {
      Copier{vcs[test.last]}.run_and_wait();
      CHECK(!stripe.is_io_in_progress());
    }
  }
  if (!test.is_lock_busy) {
    Copier{vcs[test.last]}.run_and_wait();
  }
  vcs[SYNC_WRITER].wait_for_callback(); // It is called when its document is on disk.

  SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
  for (int i = 0; i < WRITERS; ++i) {
    CAPTURE(i);
    struct {
      Doc  doc;
      char data[4];
    } found{};
    REQUIRE(pread(fileno(file), static_cast<void *>(&found), sizeof(Doc) + 4, position + i * vcs[i].agg_len) == sizeof(Doc) + 4);
    CHECK(found.doc.magic == DOC_MAGIC);
    CHECK(std::strncmp(found.data, DATA[i], 4) == 0);
    CHECK(found.doc.checksum == (test.has_checksum ? DATA[i][0] + DATA[i][1] + DATA[i][2] : DOC_NO_CHECKSUM));
  }
  cache_config_enable_checksum = false;
}

TEST_CASE("The end of a disk write starts the next one once it has copied what waited")
{
  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header;
  CacheVol           cache_vol;
  auto              *file{init_stripe_for_writing(stripe, header, cache_vol)};
  header.agg_pos = header.write_pos;

  constexpr int         WRITERS       = 2;
  constexpr int         SYNC_WRITER   = 1; // Makes a buffer that is not full go to disk.
  constexpr char const *DATA[WRITERS] = {"one", "syn"};
  WaitingVC             vcs[WRITERS]  = {&stripe, &stripe};
  DiskWritesGuard       guard{stripe};
  off_t const           position = header.write_pos;
  {
    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    stripe.io.aiocb.aio_fildes = stripe.fd;
    stripe.io.aiocb.aio_nbytes = stripe.io.aio_result = 0;
    for (int i = 0; i < WRITERS; ++i) {
      vcs[i].set_test_data(DATA[i], 4);
      vcs[i].set_write_len(4);
      vcs[i].set_agg_len(stripe.round_to_approx_size(4 + sizeof(Doc)));
      vcs[i].f.sync = vcs[i].f.use_first_key = i == SYNC_WRITER;
      REQUIRE(stripe.add_writer(&vcs[i]));
    }
  }
  stripe.aggWriteDone(AIO_EVENT_DONE, nullptr);
  {
    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    REQUIRE(header.agg_pos >= position + vcs[0].agg_len + vcs[1].agg_len); // More if the write that follows has started too.
  }
  for (auto &vc : vcs) {
    vc.wait_for_callback();
  }

  SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
  for (int i = 0; i < WRITERS; ++i) {
    char found[4] = {};
    REQUIRE(pread(fileno(file), found, 4, position + i * vcs[0].agg_len + sizeof(Doc)) == 4);
    CHECK(std::strncmp(found, DATA[i], 4) == 0);
  }
}

TEST_CASE("The headers of a document are the same whether or not it waits for a disk write")
{
  bool const waits = GENERATE(WAITS, DOES_NOT_WAIT);
  CAPTURE(waits);

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header;
  CacheVol           cache_vol;
  init_stripe_for_writing(stripe, header, cache_vol);
  header.agg_pos = header.write_pos;

  cache_rsb.hdr_vector_marshal = ts::Metrics::Counter::createPtr("unit_test.hdr.vector_marshal");
  cache_rsb.hdr_marshal        = ts::Metrics::Counter::createPtr("unit_test.hdr.marshal");
  cache_rsb.hdr_marshal_bytes  = ts::Metrics::Counter::createPtr("unit_test.hdr.marshal_bytes");

  HTTPInfo info;
  info.create();
  build_hdrs(info, "http://www.example.com/headers");
  CacheHTTPInfoVector vector;
  vector.insert(&info);

  WaitingVC       vc{&stripe};
  DiskWritesGuard guard{stripe};
  vc.set_test_data("yay", 4);
  vc.set_write_len(4);
  vc.set_header_len(vector.marshal_length());
  vc.set_agg_len(stripe.round_to_approx_size(vc.header_len + 4 + sizeof(Doc)));
  vc.frag_type       = CACHE_FRAG_TYPE_HTTP;
  vc.write_vector    = &vector;
  vc.alternate_index = 0;
  vc.f.use_first_key = 1;
  rand_CacheKey(&vc.first_key);
  rand_CacheKey(&vc.earliest_key);
  {
    SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
    if (waits) {
      stripe.io.aiocb.aio_fildes = stripe.fd;
      stripe.io.aiocb.aio_nbytes = stripe.io.aio_result = 0;
    }
    REQUIRE(stripe.add_writer(&vc));
    CHECK((vc.header_buf != nullptr) == waits);
    if (!waits) {
      stripe.aggWrite(EVENT_NONE, nullptr);
    }
  }
  if (waits) {
    stripe.aggWriteDone(AIO_EVENT_DONE, nullptr);
  }
  vc.wait_for_callback();
  CHECK(vc.agg_doc == nullptr);
  CHECK(!vc.header_buf);

  // There is padding that is never set. It is where these differ.
  std::vector<char> expected(vc.header_len, '\0'), other(vc.header_len, '\xff'), found(sizeof(Doc) + vc.header_len + 4);
  REQUIRE(vector.marshal(expected.data(), vc.header_len) == vc.header_len);
  REQUIRE(vector.marshal(other.data(), vc.header_len) == vc.header_len);
  SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
  REQUIRE(stripe.copy_from_aggregate_write_buffer(found.data(), vc.dir, found.size()));
  int differences = 0;
  for (int i = 0; i < vc.header_len; ++i) {
    differences += expected[i] == other[i] && found[sizeof(Doc) + i] != expected[i];
  }
  CHECK(differences == 0);
  CHECK(std::strncmp(found.data() + sizeof(Doc) + vc.header_len, "yay", 4) == 0);
  vector.clear();
}

// When f.evacuator is set, vc.buf must contain a Doc object including headers
// and data.
// We don't use a CacheEvacuateDocVC because the behavior under test depends
// only on the presence of the f.evacuator flag.
TEST_CASE("aggWrite behavior with f.evacuator set")
{
  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header;
  CacheVol           cache_vol;
  auto              *file{init_stripe_for_writing(stripe, header, cache_vol)};
  WaitingVC          vc{&stripe};
  DiskWritesGuard    guard{stripe};
  char              *source = new char[sizeof(Doc) + 4]{};
  const char        *yay    = "yay";
  Doc                doc{};
  doc.magic     = DOC_MAGIC;
  doc.len       = sizeof(Doc) + 4;
  doc.total_len = 4;
  doc.hlen      = 0;
  std::memcpy(source, &doc, sizeof(doc));
  std::memcpy(source + sizeof(Doc), yay, 4);
  vc.set_test_data(source, sizeof(Doc) + 4);
  vc.set_write_len(stripe.round_to_approx_size(doc.len));
  vc.set_agg_len(stripe.round_to_approx_size(vc.write_len + vc.header_len + vc.frag_len));
  vc.mark_as_evacuator();
  stripe.add_writer(&vc);

  SECTION("Given the aggregation buffer is partially full, sync is set, "
          "when we schedule aggWrite with a VC buffer containing 'yay', ")
  {
    vc.f.sync           = 1;
    vc.f.use_first_key  = 1;
    vc.write_serial     = 1;
    header.write_serial = 10;
    int document_offset = header.write_pos;
    {
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      stripe.aggWrite(EVENT_NONE, 0);
    }
    vc.wait_for_callback();

    SECTION("then some bytes should be written to disk")
    {
      CHECK(0 < header.agg_pos);
    }

    Doc doc;

    std::size_t documents_read{};
    {
      // Other threads are still alive and may interact with the
      // cache periodically, so we should always grab the lock
      // whenever we interact with the underlying file.
      SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
      fseek(file, document_offset, SEEK_SET);
      documents_read = fread(&doc, sizeof(Doc), 1, file);
    }
    REQUIRE(1 == documents_read);

    // An incorrect magic value would indicate that the document is corrupt.
    REQUIRE(DOC_MAGIC == doc.magic);

    SECTION("then the document should be single fragment.")
    {
      CHECK(doc.single_fragment());
    }

    SECTION("then the document header length should be 0.")
    {
      CHECK(0 == doc.hlen);
    }

    SECTION("then the document length should be sizeof(Doc) + 4.")
    {
      CHECK(sizeof(Doc) + 4 == doc.len);
    }

    SECTION("then the document data should contain 'yay'.")
    {
      std::size_t data_buffers_read{};
      char       *data = new char[doc.data_len()];
      {
        SCOPED_MUTEX_LOCK(lock, stripe.mutex, this_ethread());
        fseek(file, document_offset + doc.prefix_len(), SEEK_SET);
        data_buffers_read = fread(data, doc.data_len(), 1, file);
      }
      REQUIRE(1 == data_buffers_read);
      INFO("buffer content is \"" << data << "\"");
      CHECK(0 == strncmp("yay", data, 3));
      delete[] data;
    }
  }

  delete[] source;
}

TEST_CASE("get_evac_bucket returns a mutable reference")
{
  CacheDisk disk;
  init_disk(disk);
  StripeSM stripe{&disk, 10, 0};

  EvacuationBlock b1;
  b1.init                 = 0;
  b1.readers              = 0;
  b1.earliest_evacuator   = nullptr;
  b1.evac_frags.link.next = nullptr;

  EvacuationBlock b2;
  b2.init                 = 0;
  b2.readers              = 0;
  b2.earliest_evacuator   = nullptr;
  b2.evac_frags.link.next = nullptr;

  REQUIRE(stripe.evac_bucket_valid(0));
  REQUIRE(stripe.get_evac_bucket(0).empty());

  stripe.get_evac_bucket(0).push(&b1);
  CHECK_FALSE(stripe.get_evac_bucket(0).empty());
  CHECK(stripe.get_evac_bucket(0).head == &b1);

  stripe.get_evac_bucket(0).push(&b2);
  CHECK(stripe.get_evac_bucket(0).head == &b2);
  CHECK(stripe.get_evac_bucket(0).head->link.next == &b1);
}

// Exposes the protected data_blocks so the test can size the stripe without a real disk.
struct HitEvacuateWindowStripe : StripeSM {
  using StripeSM::StripeSM;

  void
  set_data_blocks(off_t n)
  {
    data_blocks = n;
  }
};

static bool
in_hit_evacuate_window(StripeSM const &stripe, off_t offset)
{
  Dir dir;

  dir_clear(&dir);
  dir_set_offset(&dir, offset + 1); // within_hit_evacuate_window() subtracts 1
  return stripe.within_hit_evacuate_window(&dir);
}

TEST_CASE("hit evacuation window is the configured share of the stripe ahead of the write cursor")
{
  CacheDisk disk;
  init_disk(disk);
  HitEvacuateWindowStripe stripe{&disk, 10, 0};
  StripeHeaderFooter      header{};
  int const               saved_percent = cache_config_hit_evacuate_percent;

  stripe.directory.header = &header;
  stripe.start            = 0;

  off_t const store_blocks = 1000000;
  off_t const dir_blocks   = store_blocks * (STORE_BLOCK_SIZE / CACHE_BLOCK_SIZE);
  auto        cursor_at    = [&](off_t block) { header.write_pos = block * CACHE_BLOCK_SIZE - AGG_SIZE; };
  auto        percent      = [&](int tenths) { return dir_blocks * tenths / 1000; };

  stripe.set_data_blocks(store_blocks);
  cache_config_hit_evacuate_percent = 10;
  stripe.recompute_hit_evacuate_window();
  CHECK(stripe.hit_evacuate_window == dir_blocks / 10);

  SECTION("cursor in the middle of the stripe")
  {
    off_t const w = percent(200);

    cursor_at(w);
    CHECK(in_hit_evacuate_window(stripe, w));
    CHECK(in_hit_evacuate_window(stripe, w + percent(90)));
    CHECK_FALSE(in_hit_evacuate_window(stripe, w + percent(110)));
    CHECK_FALSE(in_hit_evacuate_window(stripe, w - percent(50)));
    CHECK_FALSE(in_hit_evacuate_window(stripe, w - percent(59)));
  }

  SECTION("window wraps past the end of the stripe")
  {
    off_t const w = percent(970);

    cursor_at(w);
    CHECK(in_hit_evacuate_window(stripe, w + percent(20)));
    CHECK(in_hit_evacuate_window(stripe, w + percent(50) - dir_blocks));
    CHECK_FALSE(in_hit_evacuate_window(stripe, w + percent(110) - dir_blocks));
    CHECK_FALSE(in_hit_evacuate_window(stripe, w - percent(50)));
  }

  SECTION("window of a multi-TiB stripe does not overflow")
  {
    off_t const big_store_blocks = off_t{10} * 1024 * 1024 * 1024 * 1024 / STORE_BLOCK_SIZE;

    stripe.set_data_blocks(big_store_blocks);
    stripe.recompute_hit_evacuate_window();
    CHECK(stripe.hit_evacuate_window == big_store_blocks * (STORE_BLOCK_SIZE / CACHE_BLOCK_SIZE) / 10);
    CHECK(stripe.hit_evacuate_window > INT32_MAX);
  }

  SECTION("0 percent disables hit evacuation")
  {
    cache_config_hit_evacuate_percent = 0;
    stripe.recompute_hit_evacuate_window();
    cursor_at(percent(200));
    CHECK_FALSE(in_hit_evacuate_window(stripe, percent(200) + 1));
  }

  cache_config_hit_evacuate_percent = saved_percent;
}
