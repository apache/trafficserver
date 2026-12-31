/** @file

  Unit tests for CacheVC::openReadStartHead and the Read gauges Cache::open_read hands to it.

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
#include "../P_CacheDoc.h"
#include "../P_CacheInternal.h"
#include "tscore/InkErrno.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr int         READ            = static_cast<int>(CacheOpType::Read);
constexpr int         LOOKUP          = static_cast<int>(CacheOpType::Lookup);
constexpr std::size_t DOC_BUFFER_SIZE = 8192;
constexpr uint32_t    BODY_LEN        = 100;
constexpr char const *TEST_URL        = "http://www.example.com/open-read-start-head";
constexpr char const *FILLER_URL      = "http://www.example.com/open-read-start-head-filler";
// Past the aggregation buffer's high water mark, so writing this much sends what the buffer holds to disk.
constexpr std::size_t FILLER_SIZE = AGG_HIGH_WATER + 512 * 1024;

// Each wait polls every POLL_MS for at most MAX_WAIT, so a callback that never comes fails its case in ten seconds, which
// leaves an AddressSanitizer build room to spare. The limit is a clock time rather than a count of polls. The event queue
// runs any timer of 5 ms or less on the loop's next turn, so POLL_MS stays above that: a shorter one would spin, and the
// RAM hit case's probe would take the stripe lock on every turn while the flush it waits for is trying to get it.
constexpr int        POLL_MS  = 10;
constexpr ink_hrtime MAX_WAIT = HRTIME_SECONDS(10);

struct Gauges {
  int64_t cache = 0;
  int64_t vol   = 0;

  bool
  operator==(Gauges const &that) const
  {
    return cache == that.cache && vol == that.vol;
  }
};

std::ostream &
operator<<(std::ostream &os, Gauges const &g)
{
  return os << "{cache " << g.cache << ", vol " << g.vol << "}";
}

Gauges
read_gauges(StripeSM *stripe)
{
  return {ts::Metrics::Gauge::load(cache_rsb.status[READ].active),
          ts::Metrics::Gauge::load(stripe->cache_vol->vol_rsb.status[READ].active)};
}

Gauges
plus(Gauges g, int n)
{
  return {g.cache + n, g.vol + n};
}

int64_t
read_failures()
{
  return ts::Metrics::Counter::load(cache_rsb.status[READ].failure);
}

/** The stripe lock contention counters. */
Gauges
read_contention(StripeSM *stripe)
{
  return {ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention),
          ts::Metrics::Counter::load(stripe->cache_vol->vol_rsb.stripe_lock_contention)};
}

/** Whether no thread holds the mutex and no hold is waiting to be adopted. */
bool
mutex_free(ProxyMutex *m)
{
  return m->thread_holding == nullptr && m->nthread_holding == 0 && !m->adopt_pending;
}

int64_t probe_offset(StripeSM *stripe, CacheKey const &key);

/** Records what a CacheVC calls back with. On a hit it closes the VC, as a client would. */
struct Reader : public Continuation {
  Reader(ProxyMutex *m, StripeSM *s, int error) : Continuation(m), stripe(s), close_error(error) { SET_HANDLER(&Reader::handle); }

  int
  handle(int ev, void *data)
  {
    if (ev == CACHE_EVENT_OPEN_READ_RWW) {
      return EVENT_DONE;
    }
    ++calls;
    event     = ev;
    result    = reinterpret_cast<intptr_t>(data);
    gauges    = read_gauges(stripe);
    held_here = stripe->mutex->thread_holding == this_ethread();
    adopt     = stripe->mutex->adopt_pending;
    if (watch) {
      watch_offset = probe_offset(stripe, *watch);
    }
    if (on_call) {
      on_call();
    }
    if (ev == CACHE_EVENT_OPEN_WRITE && keep_write) {
      *keep_write = static_cast<CacheVC *>(data);
      return EVENT_DONE;
    }
    if (ev == CACHE_EVENT_OPEN_READ) {
      CacheVC *vc  = static_cast<CacheVC *>(data);
      hit_evacuate = vc->f.hit_evacuate;
      from_memory  = vc->f.doc_from_ram_cache;
      vc->do_io_close(close_error);
    }
    if (ev == CACHE_EVENT_OPEN_WRITE) {
      static_cast<CacheVC *>(data)->do_io_close(EINVAL);
    }
    return EVENT_DONE;
  }

  StripeSM       *stripe;
  int             close_error;
  int             calls        = 0;
  int             event        = 0;
  intptr_t        result       = 0;
  int             hit_evacuate = -1;
  int             from_memory  = -1;
  bool            held_here    = false; ///< this thread held the stripe mutex during the callback
  bool            adopt        = false; ///< a handed off stripe hold was pending during the callback
  Gauges          gauges;
  CacheKey const *watch        = nullptr; ///< if set, the callback probes for this key
  int64_t         watch_offset = -1;      ///< what that probe found, as probe_offset reports it
  CacheVC       **keep_write   = nullptr; ///< if set, where to leave the VC of an open write, for the test to close
  /// If set, run after the event, result, gauges, lock state and probe are recorded, and before a hit's flags are read
  /// and its VC is closed. Not called for OPEN_READ_RWW.
  std::function<void()> on_call;
};

/** Holds a stripe mutex from another thread, under an EThread of its own, until release(). */
class StripeLockHolder
{
public:
  explicit StripeLockHolder(ProxyMutex *m) : _m(m)
  {
    _thread = std::thread([this] {
      EThread *self = new EThread();
      self->set_specific();
      bool locked = false;
      for (int i = 0; i < 1000 && !locked; ++i) {
        locked = MUTEX_TAKE_TRY_LOCK(_m, self);
        if (!locked) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      {
        std::unique_lock<std::mutex> lk(_lock);
        _held  = locked;
        _ready = true;
        _cv.notify_all();
        _cv.wait(lk, [this] { return _release; });
      }
      if (locked) {
        Mutex_unlock(_m, self);
      }
      delete self;
    });
    std::unique_lock<std::mutex> lk(_lock);
    _cv.wait(lk, [this] { return _ready; });
  }

  ~StripeLockHolder() { release(); }

  bool
  held() const
  {
    return _held;
  }

  void
  release()
  {
    if (_thread.joinable()) {
      {
        std::lock_guard<std::mutex> lk(_lock);
        _release = true;
      }
      _cv.notify_all();
      _thread.join();
    }
  }

private:
  ProxyMutex             *_m;
  std::thread             _thread;
  std::mutex              _lock;
  std::condition_variable _cv;
  bool                    _ready   = false;
  bool                    _held    = false;
  bool                    _release = false;
};

/** Writes one object through the cache, the way CacheTestHandler does. */
class WriteOnce : public CacheTestHandler
{
public:
  WriteOnce(std::size_t size, char const *url)
  {
    _wt        = new CacheWriteTest(size, this, url);
    _wt->mutex = this->mutex;
  }

  void
  start()
  {
    this_ethread()->schedule_imm(_wt);
  }

  void
  handle_cache_event(int event, CacheTestBase *base) override
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      base->do_io_write();
      break;
    case VC_EVENT_WRITE_READY:
      base->reenable();
      break;
    case VC_EVENT_WRITE_COMPLETE:
      base->close();
      done = true;
      break;
    default:
      CHECK(false);
      base->close();
      done = failed = true;
      break;
    }
  }

  bool done   = false;
  bool failed = false;
};

Ptr<IOBufferData>
new_doc_buffer()
{
  Ptr<IOBufferData> data;
  data = new_IOBufferData(iobuffer_size_to_index(DOC_BUFFER_SIZE, MAX_BUFFER_SIZE_INDEX), MEMALIGNED);
  std::memset(data->data(), 0, DOC_BUFFER_SIZE);
  return data;
}

Doc *
init_doc(Ptr<IOBufferData> &data, CacheKey const &first_key, CacheKey const &key, uint32_t hlen)
{
  Doc *doc = reinterpret_cast<Doc *>(data->data());
  REQUIRE(sizeof(Doc) + hlen + BODY_LEN <= DOC_BUFFER_SIZE);
  doc->magic     = DOC_MAGIC;
  doc->len       = sizeof(Doc) + hlen + BODY_LEN;
  doc->hlen      = hlen;
  doc->total_len = BODY_LEN;
  doc->first_key = first_key;
  doc->key       = key;
  doc->doc_type  = CACHE_FRAG_TYPE_HTTP;
  doc->v_major   = CACHE_DB_MAJOR_VERSION;
  doc->v_minor   = CACHE_DB_MINOR_VERSION;
  doc->checksum  = DOC_NO_CHECKSUM;
  return doc;
}

/** A single fragment HTTP doc, unmarshalled as handleReadDone leaves it. A negative content_length sends no header. edit, if
    set, changes the headers before they are marshalled. */
Ptr<IOBufferData>
make_http_doc(CacheKey const &first_key, int64_t content_length = -1, std::function<void(HTTPInfo &)> const &edit = {})
{
  CacheKey object_key;
  rand_CacheKey(&object_key);

  HTTPInfo info;
  info.create();
  build_hdrs(info, TEST_URL);
  info.object_key_set(object_key);
  info.object_size_set(BODY_LEN);
  if (content_length >= 0) {
    info.response_get()->value_set_int64(static_cast<std::string_view>(MIME_FIELD_CONTENT_LENGTH), content_length);
  }
  if (edit) {
    edit(info);
  }

  int const         hlen = info.marshal_length();
  Ptr<IOBufferData> data = new_doc_buffer();
  Doc              *doc  = init_doc(data, first_key, object_key, hlen);
  REQUIRE(info.marshal(doc->hdr(), hlen) == hlen);
  info.destroy();
  REQUIRE(CacheVC::unmarshal_http_info(doc, data));
  return data;
}

/** An HTTP doc whose header block is all zeros, so CacheHTTPInfoVector::get_handles() finds no alternate.

    The block is exactly one alternate long. get_handles() only walks a block longer than that, and a longer zero block trips
    its ink_assert on the first alternate in a debug build, so this is the longest bad block that fails without asserting.
 */
Ptr<IOBufferData>
make_zero_vector_doc(CacheKey const &first_key)
{
  CacheKey object_key;
  rand_CacheKey(&object_key);
  Ptr<IOBufferData> data = new_doc_buffer();
  init_doc(data, first_key, object_key, sizeof(HTTPCacheAlt));
  return data;
}

constexpr std::string_view VARIANT_FIELD = "X-Test-Variant";

/** Gives the cached response two Vary field lines, and the cached request a value for the field the second one names. A
    request without that field matches the first line, since neither request has Accept-Encoding, and misses the second. */
void
vary_on_two_lines(HTTPInfo &info)
{
  HTTPHdr *response = info.response_get();
  for (std::string_view name : {std::string_view{"Accept-Encoding"}, VARIANT_FIELD}) {
    MIMEField *field = response->field_create(static_cast<std::string_view>(MIME_FIELD_VARY));
    response->field_value_set(field, name);
    response->field_attach(field);
  }
  info.request_get()->value_set(VARIANT_FIELD, "cached");
}

/** An HTTP doc with two alternates, unmarshalled as handleReadDone leaves it. The doc has the body of the first, whose key is
    @a resident. The second is for a request with the variant field, and its body is stored under @a other. */
Ptr<IOBufferData>
make_two_alternate_doc(CacheKey const &first_key, CacheKey resident, CacheKey other)
{
  CacheHTTPInfoVector alternates;
  for (bool is_resident : {true, false}) {
    CacheHTTPInfo info;
    info.create();
    build_hdrs(info, TEST_URL);
    vary_on_two_lines(info);
    if (is_resident) {
      info.request_get()->field_delete(VARIANT_FIELD);
    }
    info.object_key_set(is_resident ? resident : other);
    info.object_size_set(BODY_LEN);
    alternates.insert(&info);
  }

  int const         hlen = alternates.marshal_length();
  Ptr<IOBufferData> data = new_doc_buffer();
  Doc              *doc  = init_doc(data, first_key, resident, hlen);
  REQUIRE(alternates.marshal(doc->hdr(), hlen) == hlen);
  alternates.clear();
  REQUIRE(CacheVC::unmarshal_http_info(doc, data));
  return data;
}

struct Entry {
  Dir        dir;
  Dir const *last_collision = nullptr;
};

/** The first cache block past the aggregation window: where the hit evacuation window starts. */
off_t
evacuate_window_start(StripeSM *stripe)
{
  return (stripe->directory.header->write_pos + AGG_SIZE - stripe->start) / CACHE_BLOCK_SIZE;
}

/** Insert a head entry for key at cache block block, out of phase so that it reads as written last cycle, then probe for it
    the way Cache::open_read does. */
Entry
insert_entry(StripeSM *stripe, CacheKey const &key, off_t block)
{
  SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
  off_t const agg_valid_start = (stripe->directory.header->agg_pos - stripe->start + AGG_SIZE) / CACHE_BLOCK_SIZE;
  REQUIRE(block >= agg_valid_start);
  REQUIRE((block + 1) * CACHE_BLOCK_SIZE < stripe->len);

  Dir dir;
  dir_clear(&dir);
  dir_set_offset(&dir, block + 1);
  dir_set_phase(&dir, !stripe->directory.header->phase);
  dir_set_head(&dir, true);
  dir_set_approx_size(&dir, DOC_BUFFER_SIZE);
  REQUIRE(stripe->directory.insert(&key, stripe, &dir));

  Entry entry;
  dir_clear(&entry.dir);
  REQUIRE(stripe->directory.probe(&key, stripe, &entry.dir, &entry.last_collision));
  REQUIRE(dir_offset(&entry.dir) == block + 1);
  REQUIRE(stripe->dir_agg_valid(&entry.dir));
  return entry;
}

/** The offset of the entry key probes to, or 0 if it finds none. */
int64_t
probe_offset(StripeSM *stripe, CacheKey const &key)
{
  SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
  Dir        dir;
  Dir const *last_collision = nullptr;
  dir_clear(&dir);
  if (!stripe->directory.probe(&key, stripe, &dir, &last_collision)) {
    return 0;
  }
  return dir_offset(&dir);
}

} // namespace

class OpenReadStartHeadTest : public CacheInit
{
public:
  OpenReadStartHeadTest()
  {
    _request.create();
    build_hdrs(_request, TEST_URL);
    _variant_request.create();
    build_hdrs(_variant_request, TEST_URL);
    _variant_request.request_get()->value_set(VARIANT_FIELD, "cached");
  }

  ~OpenReadStartHeadTest() override
  {
    _request.destroy();
    _variant_request.destroy();
  }

  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(CacheProcessor::IsCacheEnabled() == CacheInitState::INITIALIZED);
    REQUIRE(gnstripes >= 1);
    _stripe = gstripes[0];
    add_cases();
    SET_HANDLER(&OpenReadStartHeadTest::run);
    return run(EVENT_IMMEDIATE, nullptr);
  }

private:
  // A step returns true once it is done; a step that returns false is polled again.
  using Step = std::function<bool()>;

#define EXPECT(cond)         \
  do {                       \
    if (!(cond)) {           \
      _failed.insert(_case); \
    }                        \
    INFO("case: " << _case); \
    CHECK(cond);             \
  } while (false)

  void
  begin(std::string name)
  {
    _steps.push_back([this, name] {
      _case = name;
      _cases.push_back(name);
      return true;
    });
  }

  void
  then(std::function<void()> f)
  {
    _steps.push_back([f] {
      f();
      return true;
    });
  }

  void
  wait_for(std::function<bool()> cond, std::string what)
  {
    _steps.push_back([this, cond, what] {
      if (_polls == 0) {
        _wait_start = ink_get_hrtime();
      }
      if (cond()) {
        return true;
      }
      if (ink_get_hrtime() - _wait_start >= MAX_WAIT) {
        _failed.insert(_case);
        INFO("case: " << _case);
        FAIL_CHECK("timed out waiting for " << what);
        return true;
      }
      return false;
    });
  }

  Reader *
  new_reader(StripeSM *stripe, int close_error = EINVAL)
  {
    _readers.push_back(std::make_unique<Reader>(this->mutex.get(), stripe, close_error));
    return _readers.back().get();
  }

  /** A CacheVC in the state Cache::open_read leaves for a hit whose first fragment has just been read: the entry from the
      probe, the read buffer, a completed AIO, and the Read gauges counted. */
  CacheVC *
  new_read_vc(Reader *reader, CacheKey const &key, Entry const &entry, Ptr<IOBufferData> const &data, HTTPHdr *request = nullptr)
  {
    CacheVC *vc   = new_CacheVC(reader);
    vc->first_key = vc->key = vc->earliest_key = key;
    vc->stripe                                 = _stripe;
    vc->vio.op                                 = VIO::READ;
    vc->op_type                                = READ;
    vc->frag_type                              = CACHE_FRAG_TYPE_HTTP;
    vc->request.copy_shallow(request ? request : _request.request_get());
    vc->params         = &_params;
    vc->dir            = entry.dir;
    vc->first_dir      = entry.dir;
    vc->last_collision = entry.last_collision;
    ts::Metrics::Gauge::increment(cache_rsb.status[READ].active);
    ts::Metrics::Gauge::increment(_stripe->cache_vol->vol_rsb.status[READ].active);
    vc->buf                 = data;
    vc->io.aiocb.aio_nbytes = DOC_BUFFER_SIZE;
    vc->io.aio_result       = DOC_BUFFER_SIZE;
    return vc;
  }

  /** Deliver the completed read of the first fragment to openReadStartHead and return what it returns. request, if set,
      replaces the test's own. */
  int
  start_head(Reader *reader, CacheKey const &key, Entry const &entry, Ptr<IOBufferData> const &data, HTTPHdr *request = nullptr)
  {
    CacheVC *vc = new_read_vc(reader, key, entry, data, request);
    SET_CONTINUATION_HANDLER(vc, &CacheVC::openReadStartHead);
    return vc->handleEvent(AIO_EVENT_DONE, nullptr);
  }

  /** Blocks for entries, spaced so that no two cases share one, starting past the aggregation and evacuation windows. */
  off_t
  next_block()
  {
    SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
    off_t const agg_valid_start = (_stripe->directory.header->agg_pos - _stripe->start + AGG_SIZE) / CACHE_BLOCK_SIZE;
    off_t const base            = std::max(agg_valid_start, evacuate_window_start(_stripe)) + 4096;
    return base + 64 * _next_entry++;
  }

  void add_cases();

  int
  run(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    while (_next < _steps.size()) {
      if (!_steps[_next]()) {
        ++_polls;
        this_ethread()->schedule_in(this, HRTIME_MSECONDS(POLL_MS));
        return EVENT_DONE;
      }
      ++_next;
      _polls = 0;
    }
    for (auto const &name : _cases) {
      std::printf("OpenReadStartHead case %s: %s\n", name.c_str(), _failed.count(name) ? "FAIL" : "PASS");
    }
    std::fflush(stdout);
    test_done();
    delete this;
    return EVENT_DONE;
  }

  StripeSM                            *_stripe = nullptr;
  HTTPInfo                             _request;
  HTTPInfo                             _variant_request; ///< _request with the field vary_on_two_lines adds
  MockHttpConfigAccessor               _params;
  std::vector<Step>                    _steps;
  std::size_t                          _next       = 0;
  int                                  _polls      = 0;
  ink_hrtime                           _wait_start = 0; ///< when the step being polled first ran
  int                                  _next_entry = 0;
  std::string                          _case;
  std::vector<std::string>             _cases;
  std::set<std::string>                _failed;
  std::vector<std::unique_ptr<Reader>> _readers;
  std::unique_ptr<WriteOnce>           _writer;
  std::unique_ptr<WriteOnce>           _filler;
};

void
OpenReadStartHeadTest::add_cases()
{
  // 1. The entry's first fragment belongs to another object. The probe resumes past it, finds nothing, and the read misses.
  // The foreign doc is otherwise a valid hit, so a miss that fell through into alternate selection would serve it.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto failure = std::make_shared<int64_t>();
    begin("1 collision miss");
    then([=, this] {
      rand_CacheKey(key.get());
      CacheKey foreign;
      rand_CacheKey(&foreign);
      *entry   = insert_entry(_stripe, *key, next_block());
      *reader  = new_reader(_stripe);
      *failure = read_failures();
      start_head(*reader, *key, *entry, make_http_doc(foreign));
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to fail");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_NO_DOC);
      EXPECT(read_failures() == *failure + 1);
      // A collision is not corruption: the entry stays for the object it belongs to.
      EXPECT(probe_offset(_stripe, *key) == dir_offset(&entry->dir));
    });
  }

  // 1b. A lookup that finds its object counts as a success.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto success = std::make_shared<int64_t>();
    auto failure = std::make_shared<int64_t>();
    begin("1b lookup hit");
    then([=, this] {
      rand_CacheKey(key.get());
      Entry entry  = insert_entry(_stripe, *key, next_block());
      *reader      = new_reader(_stripe);
      *success     = ts::Metrics::Counter::load(cache_rsb.status[LOOKUP].success);
      *failure     = ts::Metrics::Counter::load(cache_rsb.status[LOOKUP].failure);
      CacheVC *vc  = new_read_vc(*reader, *key, entry, make_http_doc(*key));
      vc->f.lookup = 1;
      SET_CONTINUATION_HANDLER(vc, &CacheVC::openReadStartHead);
      vc->handleEvent(AIO_EVENT_DONE, nullptr);
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the lookup to finish");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_LOOKUP);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.status[LOOKUP].success) == *success + 1);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.status[LOOKUP].failure) == *failure);
    });
  }

  // 2. The header block holds no alternate. The read fails and the entry goes, so a fresh copy can be stored and found.
  // The stripe is free, so the entry is gone before the client is called back, and the client's own write of a fresh
  // copy cannot find it. Case 3d covers a busy stripe, where the client is called back first.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto failure = std::make_shared<int64_t>();
    auto gauges  = std::make_shared<Gauges>();
    auto ret     = std::make_shared<int>(EVENT_CONT);
    begin("2 bad vector, lock free");
    then([=, this] {
      rand_CacheKey(key.get());
      *entry           = insert_entry(_stripe, *key, next_block());
      *reader          = new_reader(_stripe);
      (*reader)->watch = key.get();
      *failure         = read_failures();
      *gauges          = read_gauges(_stripe);
      *ret             = start_head(*reader, *key, *entry, make_zero_vector_doc(*key));
      // start_head returned EVENT_DONE and the gauges show the VC already freed, as 3c also checks.
      EXPECT(*ret == EVENT_DONE);
      EXPECT(read_gauges(_stripe) == *gauges);
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to fail");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_BAD_META_DATA);
      EXPECT((*reader)->watch_offset == 0);
      EXPECT(read_failures() == *failure + 1);
      EXPECT(probe_offset(_stripe, *key) == 0);
    });
  }

  // 3. The stripe is busy when the bad entry is to be removed. fail_and_remove_head has failed the read and left the
  // removal to openReadHeadRemove, and cases 3a and 3b start at that handler. It retries until the lock is free, removes
  // the entry and frees the VC, and calls nobody back. With moved set the entry is moved, as evacuation would, while
  // the removal waits, and the moved entry must survive.
  for (bool moved : {false, true}) {
    auto key        = std::make_shared<CacheKey>();
    auto reader     = std::make_shared<Reader *>();
    auto entry      = std::make_shared<Entry>();
    auto holder     = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    auto failure    = std::make_shared<int64_t>();
    auto gauges     = std::make_shared<Gauges>();
    auto new_offset = std::make_shared<int64_t>(0);
    begin(moved ? "3b bad vector, lock busy, entry moved" : "3a bad vector, lock busy");
    then([=, this] {
      rand_CacheKey(key.get());
      *entry   = insert_entry(_stripe, *key, next_block());
      *reader  = new_reader(_stripe);
      *failure = read_failures();
      *gauges  = read_gauges(_stripe);
      *holder  = std::make_unique<StripeLockHolder>(_stripe->mutex.get());
      REQUIRE((*holder)->held());

      CacheVC *vc = new_read_vc(*reader, *key, *entry, make_zero_vector_doc(*key));
      SET_CONTINUATION_HANDLER(vc, &CacheVC::openReadHeadRemove);
      int64_t const contention = ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention);
      int const     ret        = vc->handleEvent(EVENT_IMMEDIATE, nullptr);

      // The try-lock failed: the handler scheduled a retry.
      EXPECT(ret == EVENT_CONT);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention) == contention + 1);
      EXPECT(vc->trigger != nullptr);

      // The retry cannot run until this returns to the event loop, so the entry can be checked, or moved, first.
      (*holder)->release();
      EXPECT(probe_offset(_stripe, *key) == dir_offset(&entry->dir));
      if (moved) {
        SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
        Dir to = entry->dir;
        dir_set_offset(&to, dir_offset(&entry->dir) + 8);
        Dir        from        = entry->dir;
        bool const overwritten = _stripe->directory.overwrite(key.get(), _stripe, &to, &from, true);
        EXPECT(overwritten);
        *new_offset = dir_offset(&to);
      }
    });
    // free_CacheVC gives back the Read active count new_read_vc took, so the gauges coming back means the VC is done.
    wait_for([=, this] { return read_gauges(_stripe) == *gauges; }, "the retried removal to free the VC");
    then([=, this] {
      EXPECT((*reader)->calls == 0);
      EXPECT(read_failures() == *failure);
      EXPECT(probe_offset(_stripe, *key) == *new_offset);
      holder->reset();
    });
  }

  // 3c. Another thread takes the stripe while the client is called back. The stripe was free at the removal, so the
  // entry is already gone and nothing waits on the lock: openReadStartHead returns EVENT_DONE, with the VC freed.
  // Cache::open_read runs it synchronously on a RAM cache hit, and any other return would make Cache::open_read return
  // &c->_action for a read that has already called the client back. Case 3d covers a stripe already busy when the removal is tried.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto holder  = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    auto failure = std::make_shared<int64_t>();
    auto gauges  = std::make_shared<Gauges>();
    begin("3c bad vector, stripe taken during the callback");
    then([=, this] {
      rand_CacheKey(key.get());
      *entry                   = insert_entry(_stripe, *key, next_block());
      *reader                  = new_reader(_stripe);
      (*reader)->watch         = key.get();
      *failure                 = read_failures();
      *gauges                  = read_gauges(_stripe);
      (*reader)->on_call       = [=, this] { *holder = std::make_unique<StripeLockHolder>(_stripe->mutex.get()); };
      int64_t const contention = ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention);
      int const     ret        = start_head(*reader, *key, *entry, make_zero_vector_doc(*key));
      REQUIRE(*holder != nullptr);
      REQUIRE((*holder)->held());

      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_BAD_META_DATA);
      EXPECT((*reader)->watch_offset == 0);
      EXPECT(read_failures() == *failure + 1);
      EXPECT(ret == EVENT_DONE);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention) == contention);
      EXPECT(read_gauges(_stripe) == *gauges);
      (*holder)->release();
      EXPECT(probe_offset(_stripe, *key) == 0);
      holder->reset();
    });
  }

  // 3d. Unlike 3c, the stripe is already busy when fail_and_remove_head tries it. A test has no hook between
  // openReadStartHead's unlock and that try-lock, so it calls fail_and_remove_head directly. The read fails at once rather than
  // wait for the lock, returns EVENT_DONE for the reason 3c gives, and leaves the removal to openReadHeadRemove's retry.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto holder  = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    auto failure = std::make_shared<int64_t>();
    auto gauges  = std::make_shared<Gauges>();
    begin("3d bad vector, removal finds the lock busy");
    then([=, this] {
      rand_CacheKey(key.get());
      *entry   = insert_entry(_stripe, *key, next_block());
      *reader  = new_reader(_stripe);
      *failure = read_failures();
      *gauges  = read_gauges(_stripe);
      *holder  = std::make_unique<StripeLockHolder>(_stripe->mutex.get());
      REQUIRE((*holder)->held());

      CacheVC      *vc         = new_read_vc(*reader, *key, *entry, make_zero_vector_doc(*key));
      int64_t const contention = ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention);
      int const     ret        = vc->fail_and_remove_head(ECACHE_BAD_META_DATA);

      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_BAD_META_DATA);
      EXPECT(read_failures() == *failure + 1);
      EXPECT(ret == EVENT_DONE);
      // Only openReadHeadRemove's scheduled retry counts contention; fail_and_remove_head's failed try does not.
      EXPECT(ts::Metrics::Counter::load(cache_rsb.stripe_lock_contention) == contention + 1);
      (*holder)->release();
      EXPECT(probe_offset(_stripe, *key) == dir_offset(&entry->dir));
    });
    wait_for([=, this] { return read_gauges(_stripe) == *gauges; }, "the retried removal to free the VC");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT(probe_offset(_stripe, *key) == 0);
      holder->reset();
    });
  }

  // 4. A hit inside the hit evacuation window is marked for evacuation, unless it is over the size limit.
  struct EvacCase {
    char const *name;
    bool        in_window;
    int         size_limit;
    int         expect;
  };
  for (EvacCase c : {
         EvacCase{"4a hit evacuate, in window",       true,  0,            1},
         EvacCase{"4b hit evacuate, outside window",  false, 0,            0},
         EvacCase{"4c hit evacuate, over size limit", true,  BODY_LEN - 1, 0},
         EvacCase{"4d hit evacuate, at size limit",   true,  BODY_LEN,     1},
  }) {
    auto key    = std::make_shared<CacheKey>();
    auto reader = std::make_shared<Reader *>();
    auto saved  = std::make_shared<std::pair<off_t, int>>();
    begin(c.name);
    then([=, this] {
      constexpr off_t WINDOW = 64;
      rand_CacheKey(key.get());
      *saved                               = {_stripe->hit_evacuate_window, cache_config_hit_evacuate_size_limit};
      _stripe->hit_evacuate_window         = WINDOW;
      cache_config_hit_evacuate_size_limit = c.size_limit;

      off_t block;
      {
        SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
        off_t const agg_valid_start = (_stripe->directory.header->agg_pos - _stripe->start + AGG_SIZE) / CACHE_BLOCK_SIZE;
        off_t const window_start    = evacuate_window_start(_stripe);
        REQUIRE(agg_valid_start < window_start + WINDOW);
        block = c.in_window ? std::max(agg_valid_start, window_start) : std::max(agg_valid_start, window_start + 2 * WINDOW);
      }
      Entry entry = insert_entry(_stripe, *key, block);
      {
        SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
        REQUIRE(static_cast<bool>(_stripe->within_hit_evacuate_window(&entry.dir)) == c.in_window);
      }
      *reader = new_reader(_stripe);
      start_head(*reader, *key, entry, make_http_doc(*key));
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to open");
    then([=, this] {
      _stripe->hit_evacuate_window         = saved->first;
      cache_config_hit_evacuate_size_limit = saved->second;
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
      EXPECT((*reader)->hit_evacuate == c.expect);
    });
  }

  // 5. The alternate's Content-Length disagrees with its object size. The read fails as bad metadata and is counted invalid.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto invalid = std::make_shared<std::pair<int64_t, int64_t>>();
    begin("5 content length mismatch");
    then([=, this] {
      rand_CacheKey(key.get());
      *entry   = insert_entry(_stripe, *key, next_block());
      *reader  = new_reader(_stripe);
      *invalid = {ts::Metrics::Counter::load(cache_rsb.read_invalid),
                  ts::Metrics::Counter::load(_stripe->cache_vol->vol_rsb.read_invalid)};
      start_head(*reader, *key, *entry, make_http_doc(*key, BODY_LEN - 1));
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to fail");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_BAD_META_DATA);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.read_invalid) == invalid->first + 1);
      EXPECT(ts::Metrics::Counter::load(_stripe->cache_vol->vol_rsb.read_invalid) == invalid->second + 1);
      // A Content-Length mismatch fails the read but keeps the entry.
      EXPECT(probe_offset(_stripe, *key) == dir_offset(&entry->dir));
    });
  }

  // 6. The Read active gauges, through Cache::open_read. Each part reads its own baseline.
  {
    // 6a. A miss holds no VC, so the gauges are back at the baseline by the time the caller hears of it.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto attempts = std::make_shared<std::vector<Reader *>>();
    begin("6a gauges, miss");
    wait_for(
      [=, this] {
        // Start no attempt while an earlier one is still retrying on a busy stripe, so the baseline is read with no VC
        // in flight.
        if (std::any_of(attempts->begin(), attempts->end(), [](Reader *r) { return r->calls == 0; })) {
          return false;
        }
        HttpCacheKey key;
        rand_CacheKey(&key.hash);
        StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key.hash, key.hostname);
        *baseline        = read_gauges(stripe);
        *reader          = new_reader(stripe);
        attempts->push_back(*reader);
        cacheProcessor.open_read(*reader, &key, _request.request_get(), &_params);
        // A busy stripe sends open_read down its retry path, which is part 6b; try again for the try-lock miss.
        return (*reader)->calls == 1 || attempts->size() == 50;
      },
      "a miss that took the stripe lock");
    // If the last attempt found the stripe busy it is still retrying; let it finish so it cannot move a later part's
    // baseline.
    wait_for([=] { return std::all_of(attempts->begin(), attempts->end(), [](Reader *r) { return r->calls > 0; }); },
             "every attempt's read to finish");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_NO_DOC);
      EXPECT((*reader)->gauges == *baseline);
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
    });
  }
  {
    // 6b. The stripe is busy, so open_read hands the count to a VC that retries. It comes back once that VC is freed.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto holder   = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    begin("6b gauges, busy lock retry");
    then([=, this] {
      HttpCacheKey key;
      rand_CacheKey(&key.hash);
      StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key.hash, key.hostname);
      *holder          = std::make_unique<StripeLockHolder>(stripe->mutex.get());
      REQUIRE((*holder)->held());
      *baseline               = read_gauges(stripe);
      *reader                 = new_reader(stripe);
      Gauges const contention = read_contention(stripe);
      Action      *action     = cacheProcessor.open_read(*reader, &key, _request.request_get(), &_params);
      EXPECT(action != ACTION_RESULT_DONE);
      EXPECT((*reader)->calls == 0);
      EXPECT(read_gauges(stripe) == plus(*baseline, 1));
      EXPECT(read_contention(stripe) == plus(contention, 1));
      (*holder)->release();
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the retried read to miss");
    wait_for([=] { return read_gauges((*reader)->stripe) == *baseline; }, "the gauges to return to the baseline");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_NO_DOC);
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
      holder->reset();
    });
  }
  {
    // 6c. A hit holds one count while the VC is open, and close gives it back.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto key      = std::make_shared<HttpCacheKey>();
    begin("6c gauges, hit then close");
    then([=, this] {
      // The object lives at the request's own URL, so the read selects its alternate as a client's would.
      *key    = generate_key(_request);
      _writer = std::make_unique<WriteOnce>(1024, TEST_URL);
      _writer->start();
    });
    wait_for([=, this] { return _writer->done; }, "the object to be written");
    // Wait for the writer to close and leave the open directory, so the read is a plain hit rather than a read while writing.
    wait_for(
      [=] {
        StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key->hash, key->hostname);
        SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
        return stripe->open_read(&key->hash) == nullptr;
      },
      "the writer to leave the open directory");
    then([=, this] {
      EXPECT(!_writer->failed);
      StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key->hash, key->hostname);
      *baseline        = read_gauges(stripe);
      *reader          = new_reader(stripe, -1);
      cacheProcessor.open_read(*reader, key.get(), _request.request_get(), &_params);
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to open");
    wait_for([=] { return read_gauges((*reader)->stripe) == *baseline; }, "the gauges to return to the baseline");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
      EXPECT((*reader)->gauges == plus(*baseline, 1));
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
    });
  }

  {
    // 6d. As 6a, through the open_read for documents that are not HTTP, which counts its gauges the same way.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto attempts = std::make_shared<std::vector<Reader *>>();
    begin("6d gauges, miss, not HTTP");
    wait_for(
      [=, this] {
        // Start no attempt while an earlier one is still retrying on a busy stripe, so the baseline is read with no VC
        // in flight.
        if (std::any_of(attempts->begin(), attempts->end(), [](Reader *r) { return r->calls == 0; })) {
          return false;
        }
        CacheKey key;
        rand_CacheKey(&key);
        StripeSM *stripe = caches[CACHE_FRAG_TYPE_NONE]->key_to_stripe(&key, std::string_view{});
        *baseline        = read_gauges(stripe);
        *reader          = new_reader(stripe);
        attempts->push_back(*reader);
        cacheProcessor.open_read(*reader, &key, CACHE_FRAG_TYPE_NONE);
        return (*reader)->calls == 1 || attempts->size() == 50;
      },
      "a miss that took the stripe lock");
    wait_for([=] { return std::all_of(attempts->begin(), attempts->end(), [](Reader *r) { return r->calls > 0; }); },
             "every attempt's read to finish");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_NO_DOC);
      EXPECT((*reader)->gauges == *baseline);
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
    });
  }
  {
    // 6e. As 6b, through the open_read for documents that are not HTTP.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto holder   = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    begin("6e gauges, busy lock retry, not HTTP");
    then([=, this] {
      CacheKey key;
      rand_CacheKey(&key);
      StripeSM *stripe = caches[CACHE_FRAG_TYPE_NONE]->key_to_stripe(&key, std::string_view{});
      *holder          = std::make_unique<StripeLockHolder>(stripe->mutex.get());
      REQUIRE((*holder)->held());
      *baseline               = read_gauges(stripe);
      *reader                 = new_reader(stripe);
      Gauges const contention = read_contention(stripe);
      Action      *action     = cacheProcessor.open_read(*reader, &key, CACHE_FRAG_TYPE_NONE);
      EXPECT(action != ACTION_RESULT_DONE);
      EXPECT((*reader)->calls == 0);
      EXPECT(read_gauges(stripe) == plus(*baseline, 1));
      EXPECT(read_contention(stripe) == plus(contention, 1));
      (*holder)->release();
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the retried read to miss");
    wait_for([=] { return read_gauges((*reader)->stripe) == *baseline; }, "the gauges to return to the baseline");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_NO_DOC);
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
      holder->reset();
    });
  }
  {
    // 6f. A hit through the open_read for documents that are not HTTP: the VC it creates holds the count until it is
    // closed. It reads 6c's object, whose first fragment holds the whole document, so it fails too if 6c did.
    auto reader   = std::make_shared<Reader *>();
    auto baseline = std::make_shared<Gauges>();
    auto key      = std::make_shared<HttpCacheKey>();
    begin("6f gauges, hit then close, not HTTP");
    then([=, this] {
      *key             = generate_key(_request);
      StripeSM *stripe = caches[CACHE_FRAG_TYPE_NONE]->key_to_stripe(&key->hash, std::string_view{});
      *baseline        = read_gauges(stripe);
      *reader          = new_reader(stripe, -1);
      cacheProcessor.open_read(*reader, &key->hash, CACHE_FRAG_TYPE_NONE);
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to open");
    wait_for([=] { return read_gauges((*reader)->stripe) == *baseline; }, "the gauges to return to the baseline");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
      EXPECT((*reader)->gauges == plus(*baseline, 1));
      EXPECT(read_gauges((*reader)->stripe) == *baseline);
    });
  }

  // 6g. The stripe is busy when a write opens, through each open_write. The first miss of the lock counts as contention.
  for (bool http : {true, false}) {
    auto reader = std::make_shared<Reader *>();
    auto holder = std::make_shared<std::unique_ptr<StripeLockHolder>>();
    begin(http ? "6g write, busy lock retry" : "6h write, busy lock retry, not HTTP");
    then([=, this] {
      HttpCacheKey key;
      rand_CacheKey(&key.hash);
      CacheFragType const type   = http ? CACHE_FRAG_TYPE_HTTP : CACHE_FRAG_TYPE_NONE;
      StripeSM           *stripe = caches[type]->key_to_stripe(&key.hash, std::string_view{});
      *holder                    = std::make_unique<StripeLockHolder>(stripe->mutex.get());
      REQUIRE((*holder)->held());
      *reader                 = new_reader(stripe);
      Gauges const contention = read_contention(stripe);
      Action      *action     = http ? cacheProcessor.open_write(*reader, &key, nullptr) :
                                       cacheProcessor.open_write(*reader, &key.hash, CACHE_FRAG_TYPE_NONE);
      EXPECT(action != ACTION_RESULT_DONE);
      EXPECT((*reader)->calls == 0);
      EXPECT(read_contention(stripe) == plus(contention, 1));
      (*holder)->release();
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the retried write to open");
    then([=, this] {
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_WRITE);
      holder->reset();
    });
  }

  // 7. The cached response varies on two Vary field lines. A request that matches only the first misses: the read fails
  // as an alternate miss, which says nothing about the document, so the entry stays. A request that matches both hits.
  for (bool matches : {false, true}) {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto entry   = std::make_shared<Entry>();
    auto failure = std::make_shared<int64_t>();
    auto saved   = std::make_shared<int>();
    begin(matches ? "7b two Vary lines, both match" : "7a two Vary lines, second misses");
    then([=, this] {
      rand_CacheKey(key.get());
      *saved                        = cache_config_select_alternate;
      cache_config_select_alternate = 1;
      *entry                        = insert_entry(_stripe, *key, next_block());
      *reader                       = new_reader(_stripe);
      *failure                      = read_failures();
      start_head(*reader, *key, *entry, make_http_doc(*key, -1, vary_on_two_lines),
                 matches ? _variant_request.request_get() : nullptr);
    });
    wait_for([=] { return (*reader)->calls > 0; }, matches ? "the read to open" : "the read to fail");
    then([=, this] {
      cache_config_select_alternate = *saved;
      EXPECT((*reader)->calls == 1);
      if (matches) {
        EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
        EXPECT(read_failures() == *failure);
      } else {
        EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
        EXPECT((*reader)->result == -ECACHE_ALT_MISS);
        EXPECT(read_failures() == *failure + 1);
      }
      EXPECT(probe_offset(_stripe, *key) == dir_offset(&entry->dir));
    });
  }

  // 8. The alternate's Content-Length equals its object size, so the read opens and nothing is counted invalid.
  {
    auto key     = std::make_shared<CacheKey>();
    auto reader  = std::make_shared<Reader *>();
    auto invalid = std::make_shared<int64_t>();
    begin("8 content length matches");
    then([=, this] {
      rand_CacheKey(key.get());
      Entry entry = insert_entry(_stripe, *key, next_block());
      *reader     = new_reader(_stripe);
      *invalid    = ts::Metrics::Counter::load(cache_rsb.read_invalid);
      start_head(*reader, *key, entry, make_http_doc(*key, BODY_LEN));
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to open");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
      EXPECT(ts::Metrics::Counter::load(cache_rsb.read_invalid) == *invalid);
    });
  }

  // 8b. The alternate that is selected has no body, and the search for that reads the document of another object, whose
  // directory entry looks the same. So the alternate is dropped, and the one whose body is in the old head gets an entry of
  // its own, for that head and not for the other object.
  {
    auto key      = std::make_shared<CacheKey>();
    auto resident = std::make_shared<CacheKey>();
    auto reader   = std::make_shared<Reader *>();
    auto head     = std::make_shared<Entry>();
    begin("8b resident alternate, after a collision");
    then([=, this] {
      CacheKey other, foreign;
      for (CacheKey *k : {key.get(), resident.get(), &other, &foreign}) {
        rand_CacheKey(k);
      }
      *head                       = insert_entry(_stripe, *key, next_block());
      Entry const       collision = insert_entry(_stripe, other, next_block());
      Ptr<IOBufferData> data      = make_two_alternate_doc(*key, *resident, other);
      Ptr<IOBufferData> wrong     = make_http_doc(foreign);
      {
        SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
        // Nothing is on disk at these entries. The second put is for a RAM cache that only admits what it has seen before.
        for (int i = 0; i < 2; ++i) {
          _stripe->ram_cache->put(&other, wrong.get(), reinterpret_cast<Doc *>(wrong->data())->len, false,
                                  dir_offset(&collision.dir));
          _stripe->ram_cache->put(resident.get(), data.get(), reinterpret_cast<Doc *>(data->data())->len, false,
                                  dir_offset(&head->dir));
        }
      }
      *reader = new_reader(_stripe);
      start_head(*reader, *key, *head, data, _variant_request.request_get());
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to drop the alternate");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ_FAILED);
      EXPECT((*reader)->result == -ECACHE_ALT_MISS);
      // With any other entry the next read would be of a block that was never written.
      REQUIRE(probe_offset(_stripe, *resident) == dir_offset(&head->dir));

      HttpCacheKey http_key;
      http_key.hash = *key;
      *reader       = new_reader(_stripe);
      cacheProcessor.open_read(*reader, &http_key, _request.request_get(), &_params);
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read of the other alternate");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == CACHE_EVENT_OPEN_READ);
    });
  }

  // 9. A hit on the RAM cache, through Cache::open_read. open_read hands its stripe hold to openReadStartHead, which adopts
  // it and lets it go before the callback; once the read is done no hold may be left, nor a hand-off left pending. The
  // object 6c wrote is still in the aggregation buffer, so a filler write first sends it to disk. That write is
  // asynchronous and a read served from the buffer finishes at once, so the case waits until the object's entry has left
  // the buffer. It then reads the object until a read is served from the RAM cache, since the first comes from disk.
  {
    auto reader  = std::make_shared<Reader *>(nullptr);
    auto key     = std::make_shared<HttpCacheKey>();
    auto hits    = std::make_shared<int64_t>(0);
    auto ram_hit = std::make_shared<bool>(false);
    begin("9 RAM hit hand-off");
    then([=, this] {
      *key    = generate_key(_request);
      _filler = std::make_unique<WriteOnce>(FILLER_SIZE, FILLER_URL);
      _filler->start();
    });
    wait_for([=, this] { return _filler->done; }, "the filler to be written");
    then([=, this] {
      EXPECT(!_filler->failed);
      HTTPInfo filler;
      filler.create();
      build_hdrs(filler, FILLER_URL);
      HttpCacheKey const filler_key = generate_key(filler);
      filler.destroy();
      // The filler only flushes the buffer the object is in if both map to the same stripe.
      EXPECT(caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&filler_key.hash, filler_key.hostname) ==
             caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key->hash, key->hostname));
    });
    // The buffer's write to disk is done once the stripe's write position has moved past the object's entry.
    wait_for(
      [=] {
        StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key->hash, key->hostname);
        SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
        Dir        dir;
        Dir const *last_collision = nullptr;
        dir_clear(&dir);
        return stripe->directory.probe(&key->hash, stripe, &dir, &last_collision) && !stripe->dir_agg_buf_valid(&dir);
      },
      "the object to leave the aggregation buffer");
    // No read can come from the buffer now, so read until one comes from the RAM cache, bounded by the wait's own limit.
    wait_for(
      [=, this] {
        if (*reader != nullptr) {
          if ((*reader)->calls == 0) {
            return false;
          }
          *ram_hit = (*reader)->event == CACHE_EVENT_OPEN_READ && (*reader)->from_memory == 1 &&
                     ts::Metrics::Counter::load(cache_rsb.ram_cache_hits) > *hits;
          if (*ram_hit) {
            return true;
          }
        }
        StripeSM *stripe = caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key->hash, key->hostname);
        *hits            = ts::Metrics::Counter::load(cache_rsb.ram_cache_hits);
        *reader          = new_reader(stripe, -1);
        cacheProcessor.open_read(*reader, key.get(), _request.request_get(), &_params);
        return false;
      },
      "a read served from the RAM cache");
    // Cache threads take the stripe too, so wait for it to be free rather than expect it free at once.
    wait_for([=] { return mutex_free((*reader)->stripe->mutex.get()); }, "the stripe mutex to be free");
    then([=, this] {
      EXPECT(*ram_hit);
      EXPECT((*reader)->calls == 1);
      EXPECT(!(*reader)->held_here);
      EXPECT(!(*reader)->adopt);
    });
  }

  // 10. A reader waiting for a writer's next fragment read another object's fragment in its place, then ran out of retries
  // with the writer still going. The object is unfinished, so the reader must hear an error: EOS would tell a client that
  // does not know the object's size that it has all of it. The document is not bad, so its entry stays.
  {
    auto key    = std::make_shared<CacheKey>();
    auto writer = std::make_shared<Reader *>();
    auto reader = std::make_shared<Reader *>();
    auto entry  = std::make_shared<Entry>();
    auto write  = std::make_shared<CacheVC *>(nullptr);
    begin("10 retries for a writer run out");
    then([=, this] {
      HttpCacheKey http_key;
      rand_CacheKey(&http_key.hash);
      *key                  = http_key.hash;
      *writer               = new_reader(_stripe);
      (*writer)->keep_write = write.get();
      cacheProcessor.open_write(*writer, &http_key, nullptr);
    });
    wait_for([=] { return *write != nullptr; }, "the write to open");
    then([=, this] {
      CacheKey earliest;
      rand_CacheKey(&earliest);
      *entry  = insert_entry(_stripe, earliest, next_block());
      *reader = new_reader(_stripe);

      CacheVC *vc = new_read_vc(*reader, *key, *entry, new_doc_buffer());
      rand_CacheKey(&vc->key);
      vc->earliest_key      = earliest;
      vc->earliest_dir      = entry->dir;
      vc->last_collision    = nullptr;
      vc->write_vc          = *write;
      vc->writer_lock_retry = cache_config_read_while_writer_max_retries;
      vc->vio.cont          = *reader;
      (*reader)->on_call    = [vc] { vc->do_io_close(EINVAL); };
      SET_CONTINUATION_HANDLER(vc, &CacheVC::openReadReadDone);
      vc->handleEvent(AIO_EVENT_DONE, nullptr);
      EXPECT(probe_offset(_stripe, earliest) == dir_offset(&entry->dir));
    });
    wait_for([=] { return (*reader)->calls > 0; }, "the read to give up");
    then([=, this] {
      EXPECT((*reader)->calls == 1);
      EXPECT((*reader)->event == VC_EVENT_ERROR);
      EXPECT(!(*reader)->held_here);
      (*write)->do_io_close(EINVAL);
    });
  }
}

#undef EXPECT

TEST_CASE("openReadStartHead")
{
  init_cache(0);

  OpenReadStartHeadTest *init = new OpenReadStartHeadTest;

  this_ethread()->schedule_imm(init);
  this_thread()->execute();
}
