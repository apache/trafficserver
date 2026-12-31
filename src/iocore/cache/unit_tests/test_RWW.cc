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

#define LARGE_FILE 10 * 1024 * 1024
#define SMALL_FILE 10 * 1024

#define DEFAULT_URL "http://www.scw00.com/"

#include "main.h"
#include "../P_CacheInternal.h"
#include "api/HttpAPIHooks.h"
#include "api/InkAPIInternal.h"
#include "tscore/InkErrno.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <functional>
#include <string_view>
#include <utility>

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

DbgCtl dbg_ctl_cache_rww_test{"cache_rww_test"};

} // end anonymous namespace

class CacheRWWTest;

class CacheRWWTest : public CacheTestHandler
{
public:
  CacheRWWTest(size_t size, const char *url = DEFAULT_URL) : CacheTestHandler(), _size(size)
  {
    if (size != LARGE_FILE && size != SMALL_FILE) {
      REQUIRE(!"size should be LARGE_FILE or SMALL_FILE");
    }

    this->_rt = new CacheReadTest(size, this, url);
    this->_wt = new CacheWriteTest(size, this, url);

    this->_rt->mutex = this->mutex;
    this->_wt->mutex = this->mutex;

    SET_HANDLER(&CacheRWWTest::start_test);
  }
  ~CacheRWWTest() override
  {
    delete this->_rt;
    delete this->_wt;
  }

  void handle_cache_event(int event, CacheTestBase *e) override;
  int  start_test(int event, void *e);

  virtual void process_read_event(int event, CacheTestBase *base);
  virtual void process_write_event(int event, CacheTestBase *base);

  void
  close_write(int error = -1)
  {
    if (!this->_wt) {
      return;
    }

    this->_wt->close(error);
    this->_wt = nullptr;
  }

  void
  close_read(int error = -1)
  {
    if (!this->_rt) {
      return;
    }

    this->_rt->close(error);
    this->_rt = nullptr;
  }

protected:
  // start at 1 fragments
  int64_t        _latest_fragments = 1;
  size_t         _size             = 0;
  Event         *_read_event       = nullptr;
  bool           _is_read_start    = false;
  CacheTestBase *_rt               = nullptr;
  CacheTestBase *_wt               = nullptr;
};

int
CacheRWWTest::start_test(int event, void * /* e ATS_UNUSED */)
{
  REQUIRE(event == EVENT_IMMEDIATE);
  this_ethread()->schedule_imm(this->_wt);
  return 0;
}

void
CacheRWWTest::process_write_event(int event, CacheTestBase *base)
{
  switch (event) {
  case CACHE_EVENT_OPEN_WRITE:
    base->do_io_write();
    break;
  case VC_EVENT_WRITE_READY:
    // schedule read test imm
    if (this->_size != SMALL_FILE && !this->_wt->vc->fragment) {
      base->reenable();
      return;
    }

    if (!this->_is_read_start) {
      if (!this->_read_event) {
        this->_read_event = this_ethread()->schedule_imm(this->_rt);
      }
      return;
    }

    // write at least one fragment before read it
    if (this->_latest_fragments == this->_wt->vc->fragment) {
      base->reenable();
      return;
    }

    this->_latest_fragments = this->_wt->vc->fragment;
    this->_rt->reenable();
    break;
  case VC_EVENT_WRITE_COMPLETE:
    this->close_write();
    break;
  default:
    REQUIRE(event == 0);
    REQUIRE(false);
    this->close_write();
    this->close_read();
    return;
  }
}

void
CacheRWWTest::process_read_event(int event, CacheTestBase *base)
{
  switch (event) {
  case CACHE_EVENT_OPEN_READ:
    base->do_io_read();
    break;
  case CACHE_EVENT_OPEN_READ_RWW:
    break;
  case VC_EVENT_READ_READY:
    Dbg(dbg_ctl_cache_rww_test, "cache read reenable");
    this->_read_event    = nullptr;
    this->_is_read_start = true;
    break;
  case VC_EVENT_READ_COMPLETE:
    this->close_read();
    return;

  default:
    REQUIRE(false);
    this->close_write();
    this->close_read();
    return;
  }

  if (this->_wt) {
    this->_wt->reenable();
  }
}

void
CacheRWWTest::handle_cache_event(int event, CacheTestBase *base)
{
  REQUIRE(base != nullptr);

  switch (event) {
  case CACHE_EVENT_OPEN_WRITE_FAILED:
  case CACHE_EVENT_OPEN_WRITE:
  case VC_EVENT_WRITE_READY:
  case VC_EVENT_WRITE_COMPLETE:
    this->process_write_event(event, base);
    break;
  case CACHE_EVENT_OPEN_READ:
  case CACHE_EVENT_OPEN_READ_FAILED:
  case CACHE_EVENT_OPEN_READ_RWW:
  case VC_EVENT_ERROR:
  case VC_EVENT_EOS:
  case VC_EVENT_READ_READY:
  case VC_EVENT_READ_COMPLETE:
    this->process_read_event(event, base);
    break;
  default:
    REQUIRE(false);
    this->close_write();
    this->close_read();
    break;
  }

  if (this->_wt == nullptr && this->_rt == nullptr) {
    delete this;
  }

  return;
}

class CacheRWWErrorTest : public CacheRWWTest
{
public:
  CacheRWWErrorTest(size_t size, const char *url = DEFAULT_URL) : CacheRWWTest(size, url) {}
  void
  process_write_event(int event, CacheTestBase *base) override
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      base->do_io_write();
      break;
    case VC_EVENT_WRITE_READY:
      if (this->_size != SMALL_FILE && !this->_wt->vc->fragment) {
        Dbg(dbg_ctl_cache_rww_test, "cache write reenable");
        base->reenable();
        return;
      }

      if (!this->_is_read_start) {
        if (!this->_read_event) {
          this->_read_event = this_ethread()->schedule_imm(this->_rt);
        }
        return;
      }

      // Once the reader has started, abort the writer to exercise the error path.
      this->close_write(100);
      return;

    case VC_EVENT_WRITE_COMPLETE:
      REQUIRE(!"should not happen because the writer aborted");
      this->close_read();
      this->close_write();
      break;
    default:
      REQUIRE(false);
      delete this;
      return;
    }
  }

  void
  process_read_event(int event, CacheTestBase *base) override
  {
    switch (event) {
    case CACHE_EVENT_OPEN_READ:
      this->_read_event    = nullptr;
      this->_is_read_start = true;
      base->do_io_read();
      break;
    case CACHE_EVENT_OPEN_READ_FAILED:
      REQUIRE(this->_size == SMALL_FILE);
      this->close_read();
      return;
    case CACHE_EVENT_OPEN_READ_RWW:
      return;
    case VC_EVENT_READ_READY:
      if (this->_wt) {
        this->_wt->reenable();
      }
      return;

    case VC_EVENT_READ_COMPLETE:
      REQUIRE(!"should not happen because the writer aborted");
      this->close_read();
      this->close_write();
      break;
    case VC_EVENT_ERROR:
    case VC_EVENT_EOS:
      if (this->_size == LARGE_FILE) {
        REQUIRE(base->vio->ndone >= static_cast<int64_t>(1 * 1024 * 1024 - sizeof(Doc)));
      } else {
        REQUIRE(base->vio->ndone == 0);
      }
      this->close_read();
      break;
    default:
      REQUIRE(event == 0);
      this->close_read();
      this->close_write();
      break;
    }
  }

private:
  bool _is_read_start = false;
};

class CacheRWWEOSTest : public CacheRWWTest
{
public:
  CacheRWWEOSTest(size_t size, const char *url = DEFAULT_URL) : CacheRWWTest(size, url) {}

  void
  process_write_event(int event, CacheTestBase *base) override
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      base->do_io_write();
      break;
    case VC_EVENT_WRITE_READY:
      if (this->_size != SMALL_FILE && !this->_wt->vc->fragment) {
        Dbg(dbg_ctl_cache_rww_test, "cache write reenable");
        base->reenable();
        return;
      }

      if (!this->_is_read_start) {
        if (!this->_read_event) {
          this->_read_event = this_ethread()->schedule_imm(this->_rt);
        }
        return;
      }

      // write at least one fragment before read it
      if (this->_latest_fragments == this->_wt->vc->fragment) {
        base->reenable();
        return;
      }

      this->_latest_fragments = this->_wt->vc->fragment;
      this->_rt->reenable();
      break;

    case VC_EVENT_WRITE_COMPLETE:
      this->close_write();
      break;
    default:
      REQUIRE(false);
      delete this;
      return;
    }
  }

  void
  process_read_event(int event, CacheTestBase *base) override
  {
    switch (event) {
    case CACHE_EVENT_OPEN_READ:
      this->_read_event    = nullptr;
      this->_is_read_start = true;
      base->do_io_read(UINT32_MAX);
      break;
    case CACHE_EVENT_OPEN_READ_RWW:
      break;
    case VC_EVENT_READ_READY:
      if (this->_wt) {
        this->_wt->reenable();
      }
      return;

    case VC_EVENT_READ_COMPLETE:
      REQUIRE(!"should not happen because the writer aborted");
      this->close_read();
      this->close_write();
      break;
    case VC_EVENT_EOS:
      this->close_write();
      this->close_read();
      break;
    default:
      REQUIRE(event == 0);
      this->close_read();
      this->close_write();
      break;
    }
  }

private:
  bool _is_read_start = false;
};

namespace
{
constexpr float ACCEPT_ALTERNATE = 1.0;
constexpr float REJECT_ALTERNATE = 0.0;

int   select_alt_calls   = 0;
float select_alt_quality = ACCEPT_ALTERNATE;

/// Names an alternate, so that select_alt_hook() can choose it and a test can tell which one a read got.
constexpr std::string_view ALTERNATE_NAME_FIELD = "X-Test-Alternate";

/// The name of the alternate to accept. The hook rejects the others. Empty to treat all of them alike.
std::string_view select_alt_name;

/// What else happens to the cache while a plugin selects. Runs once, in the next call of the hook.
std::function<void()> during_select_alt;

/// A plugin's alternate selection hook. It checks that this thread, which reads the cache, holds no stripe lock.
int
select_alt_hook(TSCont /* contp ATS_UNUSED */, TSEvent /* event ATS_UNUSED */, void *edata)
{
  ++select_alt_calls;
  for (int i = 0; i < gnstripes; ++i) {
    CHECK(gstripes[i]->mutex->thread_holding != this_ethread());
  }
  if (during_select_alt) {
    std::exchange(during_select_alt, nullptr)();
  }
  auto *alternate     = static_cast<HttpAltInfo *>(edata);
  alternate->m_qvalue = select_alt_quality;
  if (!select_alt_name.empty() && alternate->m_cached_resp.value_get(ALTERNATE_NAME_FIELD) != select_alt_name) {
    alternate->m_qvalue = REJECT_ALTERNATE;
  }
  return 0;
}

/// Installs select_alt_hook() for the tests that follow it in the chain.
class InstallSelectAltHook : public TestContChain
{
public:
  InstallSelectAltHook() { SET_HANDLER(&InstallSelectAltHook::install); }

  int
  install(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
  {
    http_global_hooks->append(TS_HTTP_SELECT_ALT_HOOK, new INKContInternal(select_alt_hook, nullptr));
    delete this;
    return EVENT_DONE;
  }
};
} // namespace

/// Reads from a writer with a selection hook installed.
class CacheRWWHookTest : public CacheRWWTest
{
public:
  CacheRWWHookTest(size_t size, const char *url) : CacheRWWTest(size, url) {}
  ~CacheRWWHookTest() override { CHECK(select_alt_calls > _calls_before); }

private:
  int _calls_before = select_alt_calls;
};

/// Reads from a writer whose alternate the selection hook rejects. The read misses and the write goes on.
class CacheRWWRejectTest : public CacheRWWTest
{
public:
  CacheRWWRejectTest(size_t size, const char *url) : CacheRWWTest(size, url) {}
  ~CacheRWWRejectTest() override { CHECK(_has_missed); }

  void
  process_write_event(int event, CacheTestBase *base) override
  {
    if (event != VC_EVENT_WRITE_READY) {
      CacheRWWTest::process_write_event(event, base);
    } else if (_has_missed || !_wt->vc->fragment) {
      base->reenable();
    } else if (!_read_event) {
      select_alt_quality = REJECT_ALTERNATE;
      _read_event        = this_ethread()->schedule_imm(_rt);
    }
  }

  void
  process_read_event(int event, CacheTestBase * /* base ATS_UNUSED */) override
  {
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return;
    }
    CHECK(event == CACHE_EVENT_OPEN_READ_FAILED);
    select_alt_quality = ACCEPT_ALTERNATE;
    _has_missed        = true;
    close_read();
    _wt->reenable();
  }

private:
  bool _has_missed = false;
};

/** The writer aborts while the selection hook is choosing its alternate, so the reader is left with a pointer to a freed
    writer. The read has to miss.
 */
class CacheRWWWriterGoneTest : public CacheRWWTest
{
public:
  enum class Reuse {
    NO,  ///< Nothing writes the object after the abort.
    YES, ///< A second writer of the object opens at once, in the memory of the first.
  };

  CacheRWWWriterGoneTest(size_t size, const char *url, Reuse reuse) : CacheRWWTest(size, url), _url(url), _reuse(reuse) {}
  ~CacheRWWWriterGoneTest() override { CHECK(_has_missed); }

  void
  process_write_event(int event, CacheTestBase *base) override
  {
    if (event != VC_EVENT_WRITE_READY) {
      CacheRWWTest::process_write_event(event, base);
    } else if (_has_missed) {
      close_write(ECANCELED);
    } else if (_has_aborted || !_wt->vc->fragment) {
      base->reenable();
    } else if (!_read_event) {
      during_select_alt = [this] { this->replace_writer(); };
      _read_event       = this_ethread()->schedule_imm(_rt);
    }
  }

  void
  process_read_event(int event, CacheTestBase * /* base ATS_UNUSED */) override
  {
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return;
    }
    CHECK(event == CACHE_EVENT_OPEN_READ_FAILED);
    CHECK(_has_aborted);
    _has_missed = true;
    close_read();
  }

private:
  /// Wait until the disk thread has no write to finish, as it takes the stripe lock for that and the open could miss it.
  static void
  wait_for_disk(StripeSM *stripe)
  {
    constexpr int MAX_WAIT_MS = 10'000;

    auto const is_writing = [stripe] {
      SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
      return stripe->is_io_in_progress() != 0;
    };
    int waited_ms = 0;
    while (is_writing()) {
      REQUIRE(waited_ms++ < MAX_WAIT_MS);
      ink_hrtime_sleep(HRTIME_MSECONDS(1));
    }
  }

  void
  replace_writer()
  {
    CacheVC       *writer = _wt->vc;
    StripeSM      *stripe = writer->stripe;
    CacheKey const key    = writer->first_key;
    wait_for_disk(stripe);
    {
      // With the lock held already, the abort cannot miss it and put the rest off.
      SCOPED_MUTEX_LOCK(lock, stripe->mutex, this_ethread());
      close_write(ECANCELED);
      REQUIRE(stripe->open_read(&key) == nullptr);
    }
    _has_aborted = true;

    if (_reuse == Reuse::YES) {
      _wt        = new CacheWriteTest(_size, this, _url);
      _wt->mutex = mutex;
      _wt->handleEvent(EVENT_IMMEDIATE);
      REQUIRE(_wt->vc == writer);
    }
  }

  const char *_url;
  Reuse       _reuse;
  bool        _has_aborted = false;
  bool        _has_missed  = false;
};

/** Reads an object with one alternate in the cache and two more being written, and chooses each of them in turn. The read has
    to get the alternate the selection hook chose, from its own writer, or from the cache if it has none.

    In a last read the first writer aborts while the hook chooses its alternate. The other one started before the reader too and
    is still open, but the read must not take that for the writer it chose. It has to miss.
 */
class CacheRWWChooseTest : public CacheTestHandler
{
public:
  explicit CacheRWWChooseTest(const char *url) : _url(url) { SET_HANDLER(&CacheRWWChooseTest::start_test); }
  ~CacheRWWChooseTest() override
  {
    CHECK(_reads_done == NAMES.size());
    CHECK(_has_missed);
    select_alt_name = {};
  }

  int
  start_test(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    this->open_writer(CACHED);
    SET_HANDLER(&CacheRWWChooseTest::wait_until_cached);
    return EVENT_DONE;
  }

  /// Open the writers that stay open once the first one has left the open directory.
  int
  wait_until_cached(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    {
      SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
      if (_stripe->open_read(&_key) != nullptr) {
        this_ethread()->schedule_in(this, HRTIME_MSECONDS(5));
        return EVENT_CONT;
      }
    }
    this->open_writer(CACHED + 1);
    return EVENT_DONE;
  }

  void
  handle_cache_event(int event, CacheTestBase *base) override
  {
    if (base == _reader) {
      this->handle_read_event(event);
    } else {
      this->handle_write_event(event, base);
    }
  }

private:
  /// A writer that lets others write the object at the same time.
  class SharedWriter : public CacheWriteTest
  {
  public:
    using CacheWriteTest::CacheWriteTest;

    int
    start_test(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
    {
      HttpCacheKey key = generate_key(info);
      SET_HANDLER(&CacheWriteTest::write_event);
      cacheProcessor.open_write(this, &key, reinterpret_cast<CacheHTTPInfo *>(CACHE_ALLOW_MULTIPLE_WRITES));
      return EVENT_DONE;
    }
  };

  static constexpr std::array<std::string_view, 3> NAMES{"cached", "first writer", "second writer"};
  static constexpr size_t                          CACHED = 0; ///< The alternate that is in the cache.

  void
  open_writer(size_t i)
  {
    _writers[i]        = new SharedWriter(LARGE_FILE, this, _url);
    _writers[i]->mutex = mutex;
    _writers[i]->info.response_get()->value_set(ALTERNATE_NAME_FIELD, NAMES[i]);
    this_ethread()->schedule_imm(_writers[i]);
  }

  void
  handle_write_event(int event, CacheTestBase *base)
  {
    size_t const i = std::find(_writers.begin(), _writers.end(), base) - _writers.begin();
    REQUIRE(i < _writers.size());

    if (event == CACHE_EVENT_OPEN_WRITE) {
      _stripe = base->vc->stripe;
      _key    = base->vc->first_key;
      base->do_io_write();
    } else if (event == VC_EVENT_WRITE_COMPLETE) {
      REQUIRE(i == CACHED);
      base->close();
      _writers[i] = nullptr;
      this_ethread()->schedule_imm(this);
    } else {
      REQUIRE(event == VC_EVENT_WRITE_READY);
      if (i == CACHED || !base->vc->fragment) {
        base->reenable();
      } else if (i + 1 < _writers.size()) {
        // With a fragment written, this one is ready to be read from and waits.
        this->open_writer(i + 1);
      } else {
        this->open_reader(NAMES[_reads_done]);
      }
    }
  }

  void
  abort_first_writer()
  {
    // With the lock held already, the abort cannot miss it and put the rest off.
    SCOPED_MUTEX_LOCK(lock, _stripe->mutex, this_ethread());
    std::exchange(_writers[CACHED + 1], nullptr)->close(ECANCELED);
    OpenDirEntry *entry = _stripe->open_read(&_key);
    REQUIRE(entry != nullptr);
    REQUIRE(entry->num_writers == 1);
    REQUIRE(entry->writers.head == _writers[CACHED + 2]->vc);
  }

  void
  open_reader(std::string_view alternate)
  {
    select_alt_name = alternate;
    _reader         = new CacheReadTest(LARGE_FILE, this, _url);
    _reader->mutex  = mutex;
    this_ethread()->schedule_imm(_reader);
  }

  void
  handle_read_event(int event)
  {
    CAPTURE(select_alt_name);
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return;
    }
    if (_reads_done == NAMES.size()) {
      CHECK(event == CACHE_EVENT_OPEN_READ_FAILED);
      CHECK(_writers[CACHED + 1] == nullptr);
      _has_missed = true;
    } else if (event == CACHE_EVENT_OPEN_READ) {
      CacheHTTPInfo *info   = nullptr;
      CacheVC       *writer = _writers[_reads_done] ? _writers[_reads_done]->vc : nullptr;
      _reader->vc->get_http_info(&info);
      CHECK(info->response_get()->value_get(ALTERNATE_NAME_FIELD) == select_alt_name);
      CHECK(_reader->vc->write_vc == writer);
      if (_reads_done == CACHED) {
        _reader->do_io_read();
        return;
      }
    } else if (event == VC_EVENT_READ_READY) {
      return;
    } else {
      CHECK(_reads_done == CACHED);
      CHECK(event == VC_EVENT_READ_COMPLETE);
    }

    _reader->close();
    _reader = nullptr;
    if (!_has_missed) {
      if (++_reads_done < NAMES.size()) {
        this->open_reader(NAMES[_reads_done]);
      } else {
        during_select_alt = [this] { this->abort_first_writer(); };
        this->open_reader(NAMES[CACHED + 1]);
      }
      return;
    }
    for (auto *writer : _writers) {
      if (writer) {
        writer->close(ECANCELED);
      }
    }
    delete this;
  }

  const char                              *_url;
  std::array<SharedWriter *, NAMES.size()> _writers{}; ///< The writer of each alternate, or nullptr if it is not open.
  CacheReadTest                           *_reader = nullptr;
  StripeSM                                *_stripe = nullptr;
  CacheKey                                 _key;
  size_t                                   _reads_done = 0;     ///< Also the index of the alternate to choose next.
  bool                                     _has_missed = false; ///< Whether the last read, whose writer aborts, is done.
};

/** A reader that gives up on a writer that has not set its alternate, as while an origin is slow to answer. */
class CacheRWWNoAlternateTest : public CacheRWWTest
{
public:
  CacheRWWNoAlternateTest(size_t size, const char *url = DEFAULT_URL) : CacheRWWTest(size, url) {}

  void
  process_write_event(int event, CacheTestBase * /* base ATS_UNUSED */) override
  {
    REQUIRE(event == CACHE_EVENT_OPEN_WRITE);
    this_ethread()->schedule_imm(this->_rt);
  }

  void
  process_read_event(int event, CacheTestBase * /* base ATS_UNUSED */) override
  {
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return;
    }
    CHECK(event == CACHE_EVENT_OPEN_READ_FAILED);
    // The client goes on to handle its miss from this callback, which must not keep the stripe from everyone else.
    CHECK(this->_wt->vc->stripe->mutex->thread_holding != this_ethread());
    this->close_read();
    this->close_write(100);
  }
};

/** A reader that finds that the writer's last write to disk failed. */
class CacheRWWWriteFailedTest : public CacheRWWTest
{
public:
  CacheRWWWriteFailedTest(size_t size, const char *url = DEFAULT_URL) : CacheRWWTest(size, url) {}

  void
  process_write_event(int event, CacheTestBase *base) override
  {
    if (event == CACHE_EVENT_OPEN_WRITE) {
      base->do_io_write();
      return;
    }
    REQUIRE(event == VC_EVENT_WRITE_READY);
    CacheVC *vc = this->_wt->vc;
    if (!vc->fragment) {
      base->reenable();
      return;
    }
    if (!this->_read_event) {
      REQUIRE(!vc->is_io_in_progress());
      vc->io.aio_result = -EIO;
      // As with two transactions, so that this can tell which lock is held. The writer is idle until it is closed.
      this->_shared_mutex = vc->mutex;
      vc->mutex           = new_ProxyMutex();
      this->_read_event   = this_ethread()->schedule_imm(this->_rt);
    }
  }

  void
  process_read_event(int event, CacheTestBase * /* base ATS_UNUSED */) override
  {
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return;
    }
    CHECK(event == CACHE_EVENT_OPEN_READ_FAILED);
    CacheVC *vc = this->_wt->vc;
    CHECK(vc->stripe->mutex->thread_holding != this_ethread());
    // Nor must the client's work hold up the writer.
    CHECK(vc->mutex->thread_holding != this_ethread());
    vc->mutex = this->_shared_mutex;
    this->close_read();
    this->close_write(100);
  }

private:
  Ptr<ProxyMutex> _shared_mutex;
};

class CacheRWWCacheInit : public CacheInit
{
public:
  CacheRWWCacheInit() {}
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    CacheRWWTest            *crww        = new CacheRWWTest(LARGE_FILE);
    CacheRWWErrorTest       *crww_l      = new CacheRWWErrorTest(LARGE_FILE, "http://www.scw22.com/");
    CacheRWWEOSTest         *crww_eos    = new CacheRWWEOSTest(LARGE_FILE, "ttp://www.scw44.com/");
    CacheRWWNoAlternateTest *crww_no_alt = new CacheRWWNoAlternateTest(LARGE_FILE, "http://www.scw66.com/");
    CacheRWWWriteFailedTest *crww_failed = new CacheRWWWriteFailedTest(LARGE_FILE, "http://www.scw77.com/");
    TerminalTest            *tt          = new TerminalTest();

    crww->add(crww_l);
    crww->add(crww_eos);
    crww->add(crww_no_alt);
    crww->add(crww_failed);
    crww->add(new InstallSelectAltHook);
    crww->add(new CacheRWWHookTest(LARGE_FILE, "http://www.scw55.com/"));
    crww->add(new CacheRWWRejectTest(LARGE_FILE, "http://www.scw88.com/"));
    crww->add(new CacheRWWWriterGoneTest(LARGE_FILE, "http://www.scw99.com/", CacheRWWWriterGoneTest::Reuse::NO));
    crww->add(new CacheRWWWriterGoneTest(LARGE_FILE, "http://www.scw111.com/", CacheRWWWriterGoneTest::Reuse::YES));
    crww->add(new CacheRWWChooseTest("http://www.scw122.com/"));
    crww->add(tt);
    this_ethread()->schedule_imm(crww);
    delete this;
    return 0;
  }
};

TEST_CASE("cache rww", "cache")
{
  init_cache(256 * 1024 * 1024);
  cache_config_target_fragment_size = 1 * 1024 * 1024;
  CacheRWWCacheInit *init           = new CacheRWWCacheInit();

  this_ethread()->schedule_imm(init);
  this_ethread()->execute();
}
