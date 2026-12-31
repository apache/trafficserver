/** @file

  Unit tests for the Doc sanity checks in CacheVC::handleReadDone and the callers that honor them.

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
#include <cstdint>
#include <cstring>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

// Larger than every read below, so a len claimed past the read still lands inside the allocation.
constexpr std::size_t BUFFER_SIZE = 8192;

void
init_stripe_for_reading(StripeSM &stripe, StripeHeaderFooter &header)
{
  header.write_pos        = stripe.start + 8 * CACHE_BLOCK_SIZE;
  header.agg_pos          = header.write_pos;
  header.phase            = 0;
  stripe.directory.header = &header;
}

Dir
dir_at_stripe_start()
{
  Dir dir;
  dir_clear(&dir);
  dir_set_offset(&dir, 1);
  dir_set_phase(&dir, 0);
  return dir;
}

void
init_vc_for_reading(FakeVC &vc, StripeSM &stripe, Dir const &dir, CacheKey &key)
{
  vc.mutex    = new_ProxyMutex();
  vc.stripe   = &stripe;
  vc.dir      = dir;
  vc.read_key = &key;
  vc.buf      = new_IOBufferData(iobuffer_size_to_index(BUFFER_SIZE, MAX_BUFFER_SIZE_INDEX), MEMALIGNED);
  std::memset(vc.buf->data(), 0, BUFFER_SIZE);
  // Keeps the RAM cache, which this harness does not build, out of the path.
  vc.vio.op = VIO::NONE;
}

// Non-HTTP and unchecksummed, so handleReadDone never interprets the bytes after the Doc header.
Doc *
make_doc(FakeVC &vc, CacheKey const &key, uint32_t len, uint32_t hlen)
{
  Doc *doc       = reinterpret_cast<Doc *>(vc.buf->data());
  doc->magic     = DOC_MAGIC;
  doc->len       = len;
  doc->hlen      = hlen;
  doc->total_len = len - sizeof(Doc) - hlen;
  doc->first_key = key;
  doc->key       = key;
  doc->doc_type  = CACHE_FRAG_TYPE_NONE;
  doc->v_major   = CACHE_DB_MAJOR_VERSION;
  doc->v_minor   = CACHE_DB_MINOR_VERSION;
  doc->checksum  = DOC_NO_CHECKSUM;
  return doc;
}

// Stands in for do_read_call + a completed AIO: the pushed handler is what handleReadDone pops on the way out.
void
run_read_done(FakeVC &vc, std::size_t nbytes)
{
  vc.io.aiocb.aio_nbytes = nbytes;
  vc.io.aio_result       = static_cast<int64_t>(nbytes);
  vc.save_handler        = vc.handler;

  SCOPED_MUTEX_LOCK(lock, vc.mutex, this_ethread());
  vc.handleReadDone(AIO_EVENT_DONE, &vc.io);
}

struct BoundaryCase {
  std::size_t nbytes;
  uint32_t    len;
  uint32_t    hlen;
  bool        corrupt;
};

// The production crash corrupted a 4K IOBuffer freelist. Approximate sizes are multiples of 512, so a 3584-byte read lands
// in the same 4K block as a 4096-byte one, and the block's unread tail must not count as read. Each read size also has a
// corrupt row, which proves the harness gets past the dir_valid/io.ok() gate for it. A len below sizeof(Doc) would wrap the
// hlen bound and let any hlen through.
constexpr std::array<BoundaryCase, 10> boundary_cases = {
  {
   {4096, sizeof(Doc) - 1, 0, true},
   {4096, sizeof(Doc), 0, false},
   {4096, sizeof(Doc) + 100, 0, false},
   {4096, 4096, 0, false},
   {4096, 4097, 0, true},
   {4096, 4096, 4096 - sizeof(Doc), false},
   {4096, 4096, 4096 - sizeof(Doc) + 1, true},
   {3584, 3584, 0, false},
   {3584, 3585, 0, true},
   {3584, 4096, 0, true},
   }
};

} // namespace

TEST_CASE("handleReadDone checks Doc lengths at the 4K boundary", "[cache][read]")
{
  BoundaryCase c = GENERATE(from_range(boundary_cases));
  INFO("read " << c.nbytes << " len " << c.len << " hlen " << c.hlen);

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header{};
  init_stripe_for_reading(stripe, header);

  Dir      dir = dir_at_stripe_start();
  CacheKey key;
  key.b[0] = 0x1234;
  key.b[1] = 0x5678;
  REQUIRE(stripe.dir_valid(&dir));

  FakeVC vc;
  init_vc_for_reading(vc, stripe, dir, key);

  Doc *doc = make_doc(vc, key, c.len, c.hlen);
  run_read_done(vc, c.nbytes);
  CHECK(doc->magic == (c.corrupt ? DOC_CORRUPT : DOC_MAGIC));
}

namespace
{

struct CollisionCase {
  uint32_t len;
  bool     ours;
  bool     corrupt;
};

// The header block is too short to hold an alternate, so a doc that reaches unmarshal_http_info turns corrupt. The fitting
// foreign row proves STORE_COLLISION takes a foreign doc that far, so the unfit foreign row staying intact means it stopped
// before the overrun and was left for the caller's key check.
constexpr std::array<CollisionCase, 3> collision_cases = {
  {
   {4096, false, true},
   {4097, false, false},
   {4097, true, true},
   }
};

} // namespace

TEST_CASE("handleReadDone leaves an unfit Doc that is not ours as a collision", "[cache][read]")
{
  CollisionCase c = GENERATE(from_range(collision_cases));
  INFO("len " << c.len << (c.ours ? " ours" : " not ours"));

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header{};
  init_stripe_for_reading(stripe, header);

  Dir      dir = dir_at_stripe_start();
  CacheKey key;
  key.b[0] = 0x1234;
  key.b[1] = 0x5678;
  REQUIRE(stripe.dir_valid(&dir));

  CacheKey other = key;
  other.b[0]     = 0x4321;

  FakeVC vc;
  init_vc_for_reading(vc, stripe, dir, key);

  Doc *doc      = make_doc(vc, c.ours ? key : other, c.len, 8);
  doc->doc_type = CACHE_FRAG_TYPE_HTTP;
  run_read_done(vc, 4096);
  CHECK(doc->magic == (c.corrupt ? DOC_CORRUPT : DOC_MAGIC));
}

namespace
{

struct OpenWriteCallback : Continuation {
  int event = 0;

  OpenWriteCallback() : Continuation(nullptr) { SET_HANDLER(&OpenWriteCallback::handle); }

  int
  handle(int e, void * /* data ATS_UNUSED */)
  {
    event = e;
    return EVENT_DONE;
  }
};

struct OverwriteCase {
  uint32_t len;
  bool     exposed;
};

// get_header and get_single_data trust the lengths of whatever doc sits in first_buf.
constexpr std::array<OverwriteCase, 2> overwrite_cases = {
  {
   {4096, true},
   {4097, false},
   }
};

} // namespace

TEST_CASE("openWriteOverwrite keeps a corrupt Doc out of first_buf", "[cache][write]")
{
  OverwriteCase c = GENERATE(from_range(overwrite_cases));
  INFO("len " << c.len);

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header{};
  init_stripe_for_reading(stripe, header);

  Dir      dir = dir_at_stripe_start();
  CacheKey key;
  key.b[0] = 0x1234;
  key.b[1] = 0x5678;
  REQUIRE(stripe.dir_valid(&dir));

  FakeVC vc;
  init_vc_for_reading(vc, stripe, dir, key);
  vc.first_key = key;

  OpenDirEntry od{};
  vc.od = &od;
  OpenWriteCallback callback;
  vc._action      = &callback;
  CacheVC *writer = &vc;
  SET_CONTINUATION_HANDLER(writer, &CacheVC::openWriteOverwrite);

  make_doc(vc, key, c.len, 0);
  run_read_done(vc, 4096);

  CHECK(callback.event == CACHE_EVENT_OPEN_WRITE);
  CHECK(static_cast<bool>(vc.first_buf) == c.exposed);
  CHECK(dir_offset(&od.first_dir) == dir_offset(&dir));
}

namespace
{

constexpr bool SHARED = true;  ///< The RAM cache keeps and hands out the buffer that was read, its headers unmarshalled.
constexpr bool COPIED = false; ///< The RAM cache keeps a marshalled copy, and each hit gets a copy to unmarshal.

struct RamHitCase {
  char const *description; ///< What the case exercises.
  RamCache *(*factory)();  ///< Makes the RAM cache under test.
  int  compress;           ///< The value of proxy.config.cache.ram_cache.compress.
  bool is_shared;          ///< Whether hits share the buffer that was read.
};

/** Sets the RAM cache configuration for a scope. */
class RamCacheConfig
{
public:
  explicit RamCacheConfig(int compress)
    : _compress(cache_config_ram_cache_compress), _filter(cache_config_ram_cache_use_seen_filter)
  {
    cache_config_ram_cache_compress        = compress;
    cache_config_ram_cache_use_seen_filter = 0;
  }
  ~RamCacheConfig()
  {
    cache_config_ram_cache_compress        = _compress;
    cache_config_ram_cache_use_seen_filter = _filter;
  }

private:
  int _compress;
  int _filter;
};

HTTPCacheAlt *
first_alternate(IOBufferData *data)
{
  return reinterpret_cast<HTTPCacheAlt *>(reinterpret_cast<Doc *>(data->data())->hdr());
}

} // namespace

TEST_CASE("Only a RAM cache that compresses copies HTTP documents", "[cache][read][ramcache]")
{
  auto const test = GENERATE(values<RamHitCase>({
    {"LRU",                   new_RamCacheLRU,    CACHE_COMPRESSION_NONE,   SHARED},
    {"LRU, compress set",     new_RamCacheLRU,    CACHE_COMPRESSION_FASTLZ, SHARED},
    {"S3-FIFO",               new_RamCacheS3FIFO, CACHE_COMPRESSION_NONE,   SHARED},
    {"S3-FIFO, compress set", new_RamCacheS3FIFO, CACHE_COMPRESSION_FASTLZ, SHARED},
    {"CLFUS",                 new_RamCacheCLFUS,  CACHE_COMPRESSION_NONE,   SHARED},
    {"CLFUS, compress set",   new_RamCacheCLFUS,  CACHE_COMPRESSION_FASTLZ, COPIED},
  }));
  CAPTURE(test.description, test.compress);

  CacheDisk disk;
  init_disk(disk);
  StripeSM           stripe{&disk, 10, 0};
  StripeHeaderFooter header{};
  init_stripe_for_reading(stripe, header);
  CacheVol cache_vol;
  stripe.cache_vol = &cache_vol;
  for (CacheStatsBlock *rsb : {&cache_rsb, &cache_vol.vol_rsb}) {
    rsb->ram_cache_bytes  = ts::Metrics::Gauge::createPtr("unit_test.read.ram_cache.bytes");
    rsb->ram_cache_hits   = ts::Metrics::Counter::createPtr("unit_test.read.ram_cache.hits");
    rsb->ram_cache_misses = ts::Metrics::Counter::createPtr("unit_test.read.ram_cache.misses");
  }

  // Not every RAM cache frees its entries when destroyed, so keep them all reachable for leak checkers.
  static std::vector<RamCache *> &all_caches = *new std::vector<RamCache *>;
  stripe.ram_cache                           = all_caches.emplace_back(test.factory());
  {
    // CLFUS starts its background compressor in init() if compression is on by then.
    RamCacheConfig const config(CACHE_COMPRESSION_NONE);
    stripe.ram_cache->init(1 << 20, &stripe);
  }
  RamCacheConfig const config(test.compress);

  Dir      dir = dir_at_stripe_start();
  CacheKey key;
  key.b[0] = 0x1234;
  key.b[1] = 0x5678;

  HTTPInfo info;
  info.create();
  build_hdrs(info, "http://www.example.com/", "text/plain");
  int const hlen = info.marshal_length();
  REQUIRE(sizeof(Doc) + hlen <= BUFFER_SIZE);

  FakeVC miss;
  init_vc_for_reading(miss, stripe, dir, key);
  miss.vio.op   = VIO::READ;
  Doc *doc      = make_doc(miss, key, sizeof(Doc) + hlen, hlen);
  doc->doc_type = CACHE_FRAG_TYPE_HTTP;
  REQUIRE(info.marshal(doc->hdr(), hlen) == hlen);
  info.destroy();
  run_read_done(miss, BUFFER_SIZE);
  REQUIRE(doc->magic == DOC_MAGIC);
  CHECK(first_alternate(miss.buf.get())->m_magic == CacheAltMagic::ALIVE);

  // Twice, since the first hit must leave the entry fit for the next one.
  for (int hit = 0; hit < 2; ++hit) {
    CAPTURE(hit);
    FakeVC vc;
    init_vc_for_reading(vc, stripe, dir, key);
    vc.vio.op              = VIO::READ;
    vc.io.aiocb.aio_nbytes = BUFFER_SIZE;
    vc.save_handler        = vc.handler;
    {
      SCOPED_MUTEX_LOCK(lock, vc.mutex, this_ethread());
      SCOPED_MUTEX_LOCK(stripe_lock, stripe.mutex, this_ethread());
      REQUIRE(vc.handleRead(EVENT_NONE, nullptr) == EVENT_RETURN);
    }
    REQUIRE(vc.f.doc_from_ram_cache);
    CHECK((vc.buf.get() == miss.buf.get()) == test.is_shared);

    // The headers of a shared buffer are ready for use; those of a copy are still to be unmarshalled by handleReadDone.
    bool const has_to_unmarshal = vc.handler.is<&CacheVC::handleReadDone>();
    CHECK(has_to_unmarshal != test.is_shared);
    CHECK((first_alternate(vc.buf.get())->m_magic == CacheAltMagic::ALIVE) == test.is_shared);
    if (has_to_unmarshal) {
      vc.handler = vc.save_handler;
      run_read_done(vc, BUFFER_SIZE);
      CHECK(first_alternate(vc.buf.get())->m_magic == CacheAltMagic::ALIVE);
    }
  }
  stripe.first_fragment_data = nullptr;
}
