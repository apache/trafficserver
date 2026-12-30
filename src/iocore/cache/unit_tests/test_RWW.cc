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

#include <cerrno>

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
