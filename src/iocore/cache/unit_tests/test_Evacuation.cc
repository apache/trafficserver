/** @file

  Checks that what the cache is to keep is moved out of the way of the write position, and is still found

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
#include "../CacheEvacuateDocVC.h"
#include "../P_CacheDoc.h"
#include "../PreservationTable.h"
#include "../StripeSM.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>

extern int64_t cache_config_ram_cache_cutoff;

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr int64_t SMALL = 2 * 1024;        ///< Is stored in the head.
constexpr int64_t LARGE = 3 * 1024 * 1024; ///< Has several fragments after the head.

/// Together these are more than a bucket of the preservation table, so that what is done there is forgotten.
constexpr int64_t PADDING   = 8 * 1024 * 1024;
constexpr int     N_PADDING = 3;

constexpr int N_FILLERS = 4; ///< Leave less room in the write buffer than a full fragment needs.

constexpr bool IS_CONCURRENT = true;

/// What happens to the first fragment of the body, besides that it is to be kept.
enum class Meanwhile {
  NOTHING,
  LEFT_AS_READ,      ///< The only reader leaves, and only then is it to be kept, while the disk reads it to be moved.
  LEFT_AS_READ_FULL, ///< The same, when the write buffer has no room for the copy.
  LEFT_AS_QUEUED,    ///< The same, while the copy waits for room in the write buffer.
};

struct MoveCase {
  char const *description;
  int64_t     size;
  Meanwhile   meanwhile;
  int         n_wasted; ///< How many copies are not used.
};

constexpr MoveCase MOVES[] = {
  {"head",                                            SMALL, Meanwhile::NOTHING,           0},
  {"head and body",                                   LARGE, Meanwhile::NOTHING,           0},
  {"the reader leaves while it is read",              LARGE, Meanwhile::LEFT_AS_READ,      0},
  {"the reader leaves while it is read, and no room", LARGE, Meanwhile::LEFT_AS_READ_FULL, 0},
  {"the reader leaves while it is queued",            LARGE, Meanwhile::LEFT_AS_QUEUED,    1},
};

constexpr int64_t WRITE_SIZE = 32 * 1024; ///< Is less than a fragment, so that a large object gets several.

constexpr ink_hrtime POLL_INTERVAL = HRTIME_MSECONDS(5);
constexpr int        MAX_POLLS     = 2000;

/// One alternate of an object, and what writes it.
class Object : public Continuation
{
public:
  Object(char const *url, int64_t size, char const *content_type = "text/html;charset=utf-8")
    : Continuation(new_ProxyMutex()), url(url), size(size), limit(size)
  {
    info.create();
    build_hdrs(info, url, content_type);
    key = generate_key(info);
    SET_HANDLER(&Object::write_next);
  }
  ~Object() override
  {
    info.destroy();
    free_MIOBuffer(_data);
  }

  /// Write the object. All the data of a small one is there from the start, so that it is stored in the head.
  void
  write(bool is_concurrent = false)
  {
    SCOPED_MUTEX_LOCK(lock, this->mutex, this_ethread());
    free_MIOBuffer(_data);
    _data        = new_MIOBuffer(BUFFER_SIZE_INDEX_32K);
    _data_reader = _data->alloc_reader();
    _n_filled    = 0;
    _vio         = nullptr;
    last_event   = 0;
    _fill();
    cacheProcessor.open_write(this, &key, is_concurrent ? reinterpret_cast<CacheHTTPInfo *>(CACHE_ALLOW_MULTIPLE_WRITES) : nullptr);
  }

  /// Let the writer have the rest of the data.
  void
  resume()
  {
    SCOPED_MUTEX_LOCK(lock, this->mutex, this_ethread());
    limit = size;
    _fill();
    _vio->reenable();
  }

  int
  write_next(int event, void *data)
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE: {
      HTTPInfo stored; // The cache takes this over.
      stored.copy(&info);
      _vc = static_cast<CacheVC *>(data);
      _vc->set_http_info(&stored);
      _vio = _vc->do_io_write(this, size, _data_reader);
      return EVENT_CONT;
    }
    case VC_EVENT_WRITE_READY:
      if (_fill()) {
        _vio->reenable();
      }
      return EVENT_CONT;
    default:
      break;
    }
    last_event = event;
    if (_vc) {
      body_key = _vc->earliest_key;
      std::exchange(_vc, nullptr)->do_io_close(event == VC_EVENT_ERROR ? EINVAL : -1);
    }
    return EVENT_DONE;
  }

  /// Whether what was started is done, and the cache too.
  bool
  is_done()
  {
    SCOPED_MUTEX_LOCK(lock, this->mutex, this_ethread());
    SCOPED_MUTEX_LOCK(stripe_lock, this->stripe()->mutex, this_ethread());
    return last_event != 0 && !this->stripe()->open_read(&key.hash);
  }

  StripeSM *
  stripe() const
  {
    return caches[CACHE_FRAG_TYPE_HTTP]->key_to_stripe(&key.hash, key.hostname);
  }

  /// Whether the writer waits for data.
  bool
  is_open()
  {
    SCOPED_MUTEX_LOCK(lock, this->mutex, this_ethread());
    return _vio != nullptr;
  }

  std::string  url;
  int64_t      size;
  int64_t      limit; ///< How much of the data the writer gets for now.
  HTTPInfo     info;
  HttpCacheKey key;
  CacheKey     body_key;       ///< The key of the first fragment that has only data.
  int          last_event = 0; ///< What ended the write.

private:
  bool
  _fill()
  {
    int64_t const n  = _data->write(GLOBAL_DATA + _n_filled, std::min(limit - _n_filled, WRITE_SIZE));
    _n_filled       += n;
    return n > 0;
  }

  int64_t         _n_filled    = 0;
  MIOBuffer      *_data        = new_MIOBuffer(BUFFER_SIZE_INDEX_32K);
  IOBufferReader *_data_reader = nullptr;
  CacheVC        *_vc          = nullptr;
  VIO            *_vio         = nullptr;
};

/// Reads an object and compares it to what was written.
class Reader : public Continuation
{
public:
  Reader(ProxyMutex *mutex, Object &object) : Continuation(mutex), _object(object), _buffer(new_MIOBuffer(BUFFER_SIZE_INDEX_32K))
  {
    _reader = _buffer->alloc_reader();
    SET_HANDLER(&Reader::handle);
  }
  ~Reader() override { free_MIOBuffer(_buffer); }

  void
  start()
  {
    cacheProcessor.open_read(this, &_object.key, _object.info.request_get(), &_params);
  }

  int
  handle(int event, void *data)
  {
    REQUIRE(last_event == 0);
    switch (event) {
    case CACHE_EVENT_OPEN_READ_RWW:
      return EVENT_CONT;
    case CACHE_EVENT_OPEN_READ:
      vc   = static_cast<CacheVConnection *>(data);
      _vio = vc->do_io_read(this, _object.size, _buffer);
      return EVENT_CONT;
    case VC_EVENT_READ_READY:
      _check();
      _vio->reenable();
      return EVENT_CONT;
    case VC_EVENT_READ_COMPLETE:
      _check();
      [[fallthrough]];
    default:
      last_event = event;
      if (vc) {
        std::exchange(vc, nullptr)->do_io_close();
      }
      return EVENT_DONE;
    }
  }

  CacheVConnection *vc         = nullptr;
  int64_t           n_read     = 0;
  int               last_event = 0;

private:
  void
  _check()
  {
    while (_reader->block_read_avail() > 0) {
      auto const view = _reader->block_read_view();
      REQUIRE(std::memcmp(view.data(), GLOBAL_DATA + n_read, view.size()) == 0);
      n_read += view.size();
      _reader->consume(view.size());
    }
  }

  Object                &_object;
  MIOBuffer             *_buffer;
  IOBufferReader        *_reader;
  VIO                   *_vio = nullptr;
  MockHttpConfigAccessor _params;
};

/// Runs steps in order once the cache is ready. Each is repeated until it returns @c true.
class ScriptBase : public CacheInit
{
protected:
  void
  _then(std::function<bool()> step)
  {
    _steps.push_back(std::move(step));
  }

  /// Start. This deletes itself, and ends the test, after the last step.
  void
  _run()
  {
    SET_HANDLER(&ScriptBase::_next);
    this_ethread()->schedule_imm(this);
  }

  int _polls = 0; ///< How often the step was repeated.

private:
  int
  _next(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
  {
    if (_steps.empty()) {
      TEST_DONE();
      delete this;
      return EVENT_DONE;
    }
    if (_steps.front()()) {
      _steps.pop_front();
      _polls = 0;
    } else {
      REQUIRE(++_polls < MAX_POLLS);
    }
    this_ethread()->schedule_in(this, _polls ? POLL_INTERVAL : 0);
    return EVENT_CONT;
  }

  std::deque<std::function<bool()>> _steps;
};

/// Takes up room in the write buffer, and is not in the directory.
class Filler : public CacheVC
{
public:
  static constexpr int SIZE = 850 * 1024;

  explicit Filler(StripeSM *for_stripe)
  {
    this->stripe = for_stripe;
    this->mutex  = for_stripe->mutex;
    rand_CacheKey(&this->key);
    this->first_key = this->earliest_key = this->key;
    this->blocks                         = new_IOBufferBlock();
    this->blocks->alloc(iobuffer_size_to_index(SIZE, MAX_BUFFER_SIZE_INDEX));
    memset(this->blocks->start(), 'x', SIZE);
    this->blocks->fill(SIZE);
    this->write_len = SIZE;
    this->total_len = SIZE;
    this->agg_len   = for_stripe->round_to_approx_size(SIZE + sizeof(Doc));
  }
};

/// Is told when a stripe has written its buffer to disk.
class Flush : public CacheSync
{
public:
  Flush() { SET_HANDLER(&Flush::done); }

  int
  done(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
  {
    is_done = true;
    return EVENT_DONE;
  }

  bool is_done = false;
};

class Script : public ScriptBase
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */) override
  {
    _stripe = gstripes[0];
    _then([this] {
      // What is read has to come from where it was moved to.
      _cutoff           = std::exchange(cache_config_ram_cache_cutoff, 1);
      _rewrite_max_size = std::exchange(cache_config_alt_rewrite_max_size, 0); // So the first body stays where it is.
      return true;
    });
    for (MoveCase const &test : MOVES) {
      _add(test);
    }
    _add_writer();
    _add_resident_alternate();
    _then([this] {
      cache_config_ram_cache_cutoff     = _cutoff;
      cache_config_alt_rewrite_max_size = _rewrite_max_size;
      return true;
    });
    this->_run();
    return 0;
  }

private:
  /// An object of the stripe that is tested. Each @a name is for another one.
  Object &
  _make(char const *name, int64_t size, char const *content_type = "text/html;charset=utf-8")
  {
    for (int i = 0;; ++i) {
      std::string const url    = "http://evacuation.example.com/" + std::string{name} + "/" + std::to_string(i);
      Object           &object = _objects.emplace_back(url.c_str(), size, content_type);
      if (object.stripe() == _stripe) {
        return object;
      }
      _objects.pop_back();
    }
  }

  void
  _write(Object &object)
  {
    _then([&object] { return object.write(), true; });
    _finish(object);
  }

  void
  _finish(Object &object)
  {
    _then([&object] { return object.is_done(); });
    _then([&object] {
      CHECK(object.last_event == VC_EVENT_WRITE_COMPLETE);
      return true;
    });
  }

  void
  _read(Object &object)
  {
    _then([&, this] {
      _reader = std::make_unique<Reader>(this->mutex.get(), object);
      _reader->start();
      return true;
    });
    _then([this] { return _reader->last_event != 0; });
    _then([&object, this] {
      CHECK(_reader->last_event == VC_EVENT_READ_COMPLETE);
      CHECK(_reader->n_read == object.size);
      return true;
    });
  }

  /// Get what was written to disk, and start again at the front of the stripe.
  void
  _wrap()
  {
    _then([this] {
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      if (!this->_is_idle()) {
        return false;
      }
      if (_stripe->get_agg_buf_pos() > 0) {
        _flush.is_done            = false;
        _stripe->dir_sync_waiting = true;
        _stripe->waiting_dir_sync = &_flush;
        _stripe->aggWrite(EVENT_NONE, nullptr);
      } else {
        _flush.is_done = true;
      }
      return true;
    });
    _then([this] {
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      if (!_flush.is_done || !this->_is_idle()) {
        return false;
      }
      REQUIRE(_stripe->get_agg_buf_pos() == 0);
      _stripe->agg_wrap();
      return true;
    });
  }

  /// Overwrite what was not moved.
  void
  _pad()
  {
    for (int i = 0; i < N_PADDING; ++i) {
      _write(_make(("padding" + std::to_string(_n_padding++)).c_str(), PADDING));
    }
    _then([this] {
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      return this->_is_idle();
    });
  }

  bool
  _is_idle() const
  {
    return !_stripe->is_io_in_progress() && !_stripe->get_pending_writers().head;
  }

  /// Find a fragment that is in the directory.
  Dir
  _find(CacheKey const &key, bool is_head) const
  {
    SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
    Dir        dir;
    Dir const *last_collision = nullptr;
    while (_stripe->directory.probe(&key, _stripe, &dir, &last_collision)) {
      if (static_cast<bool>(dir_head(&dir)) == is_head) {
        return dir;
      }
    }
    dir_clear(&dir);
    return dir;
  }

  bool
  _is_stored(CacheKey const &key, bool is_head) const
  {
    Dir const dir = _find(key, is_head);
    return !dir_is_empty(&dir);
  }

  /// Whether what was at @a from is in the directory, and elsewhere.
  bool
  _is_moved(CacheKey const &key, Dir const &from) const
  {
    Dir const dir = _find(key, true);
    return !dir_is_empty(&dir) && !dir_is_same_place(&dir, &from);
  }

  void
  _add(MoveCase const &test)
  {
    Object &object = _make(std::to_string(&test - MOVES).c_str(), test.size);
    _wrap();
    _write(object);
    _wrap();
    _then([&, this] {
      CAPTURE(test.description);
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      _n_moved     = ts::Metrics::Counter::load(cache_rsb.gc_frags_evacuated);
      _n_fragments = 1;
      _head        = _find(object.key.hash, true);
      REQUIRE(!dir_is_empty(&_head));
      if (test.size == LARGE) {
        _earliest_key = object.body_key;
        for (CacheKey key = _earliest_key; this->_is_stored(key, _n_fragments == 1); next_CacheKey(&key, &key)) {
          ++_n_fragments;
        }
        REQUIRE(_n_fragments >= 4);
        _earliest = _find(_earliest_key, true);
        this->_keep_earliest(test.meanwhile);
      }
      _stripe->force_evacuate_head(&_head, 0);
      return true;
    });
    _pad();
    _then([&, this] {
      CAPTURE(test.description);
      CHECK(ts::Metrics::Counter::load(cache_rsb.gc_frags_evacuated) - _n_moved == _n_fragments + test.n_wasted);
      CHECK(this->_is_moved(object.key.hash, _head));
      if (test.size == LARGE) {
        CHECK(this->_is_moved(_earliest_key, _earliest));
        SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
        Dir unused;
        CHECK(!dir_lookaside_probe(&_earliest_key, _stripe, &unused, nullptr));
      }
      return true;
    });
    _read(object);
  }

  /// The caller has the stripe lock.
  void
  _keep_earliest(Meanwhile meanwhile)
  {
    Dir const from = _earliest;

    if (meanwhile == Meanwhile::LEFT_AS_READ_FULL || meanwhile == Meanwhile::LEFT_AS_QUEUED) {
      this->_fill_buffer();
    }
    if (meanwhile != Meanwhile::NOTHING) {
      _stripe->get_preserved_dirs().acquire(from, _earliest_key);
    }
    if (meanwhile == Meanwhile::LEFT_AS_READ || meanwhile == Meanwhile::LEFT_AS_READ_FULL) {
      off_t const pos = _stripe->directory.header->write_pos;
      REQUIRE(_stripe->evac_range(pos, pos + EVACUATION_SIZE, !_stripe->directory.header->phase) < 0);
    } else if (meanwhile == Meanwhile::LEFT_AS_QUEUED) {
      int const nbytes                      = dir_approx_size(&from);
      _stripe->doc_evacuator                = new_DocEvacuator(nbytes, _stripe);
      _stripe->doc_evacuator->overwrite_dir = from;
      REQUIRE(pread(_stripe->fd, _stripe->doc_evacuator->buf->data(), nbytes, _stripe->vol_offset(&from)) == nbytes);
      _stripe->get_preserved_dirs().find(from)->f.done = 1;
      _stripe->io.aiocb.aio_fildes                     = _stripe->fd;
      _stripe->evacuateDocReadDone(AIO_EVENT_DONE, nullptr);
      REQUIRE(_stripe->get_pending_writers().head);
    }
    if (meanwhile != Meanwhile::NOTHING) {
      _stripe->get_preserved_dirs().release(from);
      REQUIRE(!_stripe->get_preserved_dirs().find(from));
    }
    _stripe->force_evacuate_head(&from, 0);
  }

  /// Leave less room in the write buffer than a full fragment needs. The caller has the stripe lock.
  void
  _fill_buffer()
  {
    Queue<CacheVC, Continuation::Link_link> copied;
    for (int i = 0; i < N_FILLERS; ++i) {
      REQUIRE(_stripe->add_writer(&_fillers.emplace_back(_stripe)));
    }
    _stripe->aggregate_pending_writes(copied);
    REQUIRE(!_stripe->get_pending_writers().head);
    REQUIRE(!_stripe->is_io_in_progress());
  }

  /// Have the head of @a object moved.
  void
  _move_head(Object &object)
  {
    _then([&object, this] {
      _head = _find(object.key.hash, true);
      REQUIRE(!dir_is_empty(&_head));
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      _stripe->force_evacuate_head(&_head, 0);
      return true;
    });
    _pad();
    _then([&object, this] {
      CHECK(this->_is_moved(object.key.hash, _head));
      return true;
    });
  }

  /// A writer that has read the head replaces it, though it has been moved.
  void
  _add_writer()
  {
    Object &html  = _make("writer", SMALL);
    Object &image = _objects.emplace_back(html.url.c_str(), LARGE, "image/jpeg");
    _wrap();
    _write(html);
    _wrap();
    _then([&image] {
      image.limit = 1;
      image.write();
      return true;
    });
    _then([&image] { return image.is_open(); });
    _move_head(html);
    _then([&image] { return image.resume(), true; });
    _finish(image);
    _read(html);
    _read(image);
  }

  /// A body in a head that a later writer replaces is still found, though it has been moved.
  void
  _add_resident_alternate()
  {
    Object &html  = _make("resident", SMALL);
    Object &image = _objects.emplace_back(html.url.c_str(), LARGE, "image/jpeg");
    _wrap();
    _then([&image] {
      image.limit = 1;
      image.write(IS_CONCURRENT);
      return true;
    });
    _then([&image] { return image.is_open(); });
    _then([&html] { return html.write(IS_CONCURRENT), true; });
    _then([&html] { return html.last_event != 0; });
    _then([&html] {
      CHECK(html.last_event == VC_EVENT_WRITE_COMPLETE);
      return true;
    });
    _then([&html, this] { return this->_is_stored(html.key.hash, true); });
    _wrap();
    _move_head(html);
    _then([&image] { return image.resume(), true; });
    _finish(image);
    _read(html);
    _read(image);
  }

  StripeSM               *_stripe = nullptr;
  std::list<Object>       _objects;
  std::unique_ptr<Reader> _reader;
  Flush                   _flush;
  std::list<Filler>       _fillers;
  Dir                     _head;
  Dir                     _earliest;
  CacheKey                _earliest_key;
  int                     _n_fragments      = 0;
  int                     _n_padding        = 0;
  int64_t                 _n_moved          = 0; ///< Before the test.
  int64_t                 _cutoff           = 0;
  int                     _rewrite_max_size = 0;
};
} // namespace

TEST_CASE("What is to be kept is moved before it is overwritten", "[cache][evacuation]")
{
  init_cache(256 * 1024 * 1024);
  this_ethread()->schedule_imm(new Script);
  this_thread()->execute();
}

TEST_CASE("A writer follows the head that it read", "[cache][evacuation]")
{
  auto const at = [](int64_t offset) {
    Dir dir;
    dir_clear(&dir);
    dir_set_offset(&dir, offset);
    return dir;
  };
  Dir const    from  = at(1);
  Dir const    to    = at(2);
  Dir const    other = at(3);
  OpenDirEntry od{};
  od.first_dir      = other;
  od.single_doc_dir = from;
  dir_set_tag(&od.single_doc_dir, 7);

  auto const offset_now = [&od](Dir const &dir) {
    Dir const now = od.current(dir);
    return dir_offset(&now);
  };

  CHECK(offset_now(from) == dir_offset(&from));
  od.head_moved(from, to);
  CHECK(offset_now(from) == dir_offset(&to));
  CHECK(offset_now(to) == dir_offset(&to));
  CHECK(offset_now(other) == dir_offset(&other));
  CHECK(dir_offset(&od.first_dir) == dir_offset(&other));
  CHECK(dir_offset(&od.single_doc_dir) == dir_offset(&to));
  CHECK(dir_tag(&od.single_doc_dir) == 7);
}
