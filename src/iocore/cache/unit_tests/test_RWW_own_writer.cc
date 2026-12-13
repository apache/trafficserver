/** @file

  Unit tests for CacheProcessor::open_read_from_writer.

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

#include "main.h"
#include "../P_CacheInternal.h"
#include "tscore/InkErrno.h"

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

DbgCtl dbg_ctl_own_writer_test{"cache_own_writer_test"};

/// When the reader is opened relative to its writer, and how the writer ends.
enum class Scenario {
  OPEN_BEFORE_FIRST_FRAGMENT, ///< Open right after set_http_info, before any body byte.
  OPEN_AFTER_FRAGMENTS,       ///< Open once the writer has written two fragments.
  WRITER_CLOSED_FIRST,        ///< Open before any body byte; a small writer has left by the time the reader runs again.
  WRITER_ABORTS_AFTER_OPEN,   ///< Abort the writer after the reader has read some data.
  WRITER_ABORTS_BEFORE_OPEN,  ///< Abort the writer right after opening the reader.
  READER_CLOSES_EARLY,        ///< Open before any body byte; close the reader at its first data while the writer goes on.
  READER_CANCELS_OPEN,        ///< Open before any body byte and cancel the open at once; the writer goes on.
};

/// How the scenario must end for it to pass.
enum class Expect {
  READ_COMPLETE,   ///< Every byte, matching what the writer wrote.
  READ_ERROR,      ///< VC_EVENT_ERROR after the reader opened.
  OPEN_NO_DOC,     ///< CACHE_EVENT_OPEN_READ_FAILED with -ECACHE_NO_DOC.
  WRITER_COMPLETE, ///< The writer finishes after the reader has gone.
  OPEN_CANCELLED,  ///< Nothing reaches the reader, and the writer finishes.
};

/// Counts how often the reader asks for its poll delay, so a test can tell the reader uses the caller's settings.
class CountingConfigAccessor : public MockHttpConfigAccessor
{
public:
  int
  get_read_while_writer_retry_delay() const override
  {
    ++this->retry_delay_calls;
    return MockHttpConfigAccessor::get_read_while_writer_retry_delay();
  }

  mutable int retry_delay_calls = 0; ///< Number of polls that took their delay from this accessor.
};

/// The reader of a writer's own object, opened with open_read_from_writer instead of a key lookup.
class CacheOwnWriterReadTest : public CacheReadTest
{
public:
  CacheOwnWriterReadTest(size_t size, CacheTestHandler *cont, const char *url) : CacheReadTest(size, cont, url) {}

  int
  start_test(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(this->writer != nullptr);
    SET_HANDLER(&CacheOwnWriterReadTest::own_read_event);
    Action *action = cacheProcessor.open_read_from_writer(this, this->writer, &this->reader_params);
    if (action != ACTION_RESULT_DONE) {
      this->open_action = action;
    }
    return 0;
  }

  int
  own_read_event(int event, void *e)
  {
    if (event == CACHE_EVENT_OPEN_READ_FAILED) {
      this->open_error = reinterpret_cast<intptr_t>(e);
    }
    return this->read_event(event, e);
  }

  CountingConfigAccessor reader_params;
  CacheVConnection      *writer      = nullptr;
  intptr_t               open_error  = 0;
  Action                *open_action = nullptr;
};

class CacheOwnWriterTest : public CacheTestHandler
{
public:
  CacheOwnWriterTest(const char *description, Scenario scenario, Expect expect, size_t size, const char *url)
    : _description(description), _scenario(scenario), _expect(expect)
  {
    auto *rt  = new CacheOwnWriterReadTest(size, this, url);
    this->_wt = new CacheWriteTest(size, this, url);
    if (scenario == Scenario::WRITER_CLOSED_FIRST) {
      // The reader sends no request, so a request that does not match the Vary would only matter if it re-selected.
      auto *wt = static_cast<CacheWriteTest *>(this->_wt);
      wt->info.response_get()->value_set(static_cast<std::string_view>("Vary"), "X-Test");
      wt->info.request_get()->value_set(static_cast<std::string_view>("X-Test"), "a");
    }
    this->_rt        = rt;
    this->_rt->mutex = this->mutex;
    this->_wt->mutex = this->mutex;
    SET_HANDLER(&CacheOwnWriterTest::start_test);
  }

  ~CacheOwnWriterTest() override
  {
    if (this->_watchdog) {
      this->_watchdog->cancel();
    }
    delete this->_rt;
    delete this->_wt;
  }

  int
  start_test(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    Dbg(dbg_ctl_own_writer_test, "start: %s", this->_description);
    SET_HANDLER(&CacheOwnWriterTest::watchdog_event);
    this->_watchdog = this_ethread()->schedule_in(this, HRTIME_SECONDS(10));
    this_ethread()->schedule_imm(this->_wt);
    return 0;
  }

  int
  watchdog_event(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    this->_watchdog = nullptr;
    FAIL(this->_description << ": did not finish within 10 seconds");
    return 0;
  }

  void
  handle_cache_event(int event, CacheTestBase *base) override
  {
    REQUIRE(base != nullptr);
    if (base == this->_wt) {
      this->process_write_event(event);
    } else {
      this->process_read_event(event);
    }
    if (this->_wt == nullptr && this->_rt == nullptr) {
      delete this;
    }
  }

private:
  void
  open_reader()
  {
    auto *rt                = static_cast<CacheOwnWriterReadTest *>(this->_rt);
    rt->writer              = this->_wt->vc;
    this->_is_reader_opened = true;
    rt->start_test(EVENT_IMMEDIATE, nullptr);
  }

  void
  process_write_event(int event)
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      this->_wt->do_io_write();
      if (this->_scenario == Scenario::OPEN_BEFORE_FIRST_FRAGMENT || this->_scenario == Scenario::WRITER_CLOSED_FIRST ||
          this->_scenario == Scenario::READER_CLOSES_EARLY) {
        this->open_reader();
      } else if (this->_scenario == Scenario::WRITER_ABORTS_BEFORE_OPEN) {
        this->open_reader();
        this->close_write(1);
      } else if (this->_scenario == Scenario::READER_CANCELS_OPEN) {
        this->open_reader();
        auto *rt = static_cast<CacheOwnWriterReadTest *>(this->_rt);
        REQUIRE(rt->open_action != nullptr);
        rt->open_action->cancel();
        rt->open_action = nullptr;
      }
      break;
    case VC_EVENT_WRITE_READY:
      if (this->_scenario == Scenario::OPEN_AFTER_FRAGMENTS || this->_scenario == Scenario::WRITER_ABORTS_AFTER_OPEN) {
        if (!this->_is_reader_opened && this->_wt->vc->fragment >= 2) {
          this->open_reader();
        }
        if (this->_scenario == Scenario::WRITER_ABORTS_AFTER_OPEN && this->_is_reader_opened) {
          // Hold the writer until the reader has data, so the abort lands mid-read.
          if (this->_has_read_data) {
            this->close_write(1);
          }
          return;
        }
      }
      if (this->_scenario == Scenario::READER_CLOSES_EARLY && !this->_has_read_data && this->_wt->vc->fragment >= 1) {
        // Hold the writer until the reader has data, so the reader closes while the writer still writes.
        return;
      }
      this->_wt->reenable();
      break;
    case VC_EVENT_WRITE_COMPLETE:
      CHECK((this->_expect == Expect::READ_COMPLETE || this->_expect == Expect::WRITER_COMPLETE ||
             this->_expect == Expect::OPEN_CANCELLED));
      this->close_write();
      if (this->_expect == Expect::OPEN_CANCELLED) {
        this->close_read();
      }
      break;
    default:
      FAIL_CHECK(this->_description << ": unexpected write event " << event);
      this->close_write();
      this->close_read();
      break;
    }
  }

  void
  process_read_event(int event)
  {
    auto *rt = static_cast<CacheOwnWriterReadTest *>(this->_rt);
    switch (event) {
    case CACHE_EVENT_OPEN_READ:
      CHECK(this->_expect != Expect::OPEN_NO_DOC);
      CHECK(this->_expect != Expect::OPEN_CANCELLED);
      if (this->_wt != nullptr) {
        // Only other transactions' readers keep the HTTP layer from ending the write early, but the own reader still
        // keeps the write from being dropped under aggregation backlog.
        CHECK_FALSE(this->_wt->vc->has_readers());
        CHECK(static_cast<CacheVC *>(this->_wt->vc)->f.readers);
      }
      this->_rt->do_io_read();
      break;
    case CACHE_EVENT_OPEN_READ_FAILED:
      CHECK(this->_expect == Expect::OPEN_NO_DOC);
      CHECK(rt->open_error == -ECACHE_NO_DOC);
      Dbg(dbg_ctl_own_writer_test, "%s: open failed with %" PRIdPTR, this->_description, rt->open_error);
      this->close_read();
      return;
    case VC_EVENT_READ_READY:
      this->_has_read_data = true;
      if (this->_scenario == Scenario::READER_CLOSES_EARLY) {
        CHECK(this->_wt != nullptr);
        this->close_read();
        break;
      }
      this->_rt->reenable();
      break;
    case VC_EVENT_READ_COMPLETE:
      CHECK(this->_expect == Expect::READ_COMPLETE);
      if (this->_scenario == Scenario::OPEN_BEFORE_FIRST_FRAGMENT) {
        // Opened before any fragment, the reader polled at least once.
        CHECK(rt->reader_params.retry_delay_calls > 0);
      }
      Dbg(dbg_ctl_own_writer_test, "%s: read complete", this->_description);
      this->close_read();
      return;
    case VC_EVENT_ERROR:
    case VC_EVENT_EOS:
      CHECK(this->_expect == Expect::READ_ERROR);
      CHECK(event == VC_EVENT_ERROR);
      this->close_read();
      return;
    default:
      FAIL_CHECK(this->_description << ": unexpected read event " << event);
      this->close_read();
      this->close_write();
      return;
    }
    if (this->_wt) {
      this->_wt->reenable();
    }
  }

  void
  close_write(int error = -1)
  {
    if (this->_wt) {
      this->_wt->close(error);
      this->_wt = nullptr;
    }
  }

  void
  close_read()
  {
    if (this->_rt) {
      this->_rt->close();
      this->_rt = nullptr;
    }
  }

  const char *_description;
  Scenario    _scenario;
  Expect      _expect;
  bool        _is_reader_opened = false;
  bool        _has_read_data    = false;
  Event      *_watchdog         = nullptr;
};

class CacheOwnWriterCacheInit : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    auto *first = new CacheOwnWriterTest("open before first fragment", Scenario::OPEN_BEFORE_FIRST_FRAGMENT, Expect::READ_COMPLETE,
                                         LARGE_FILE, "http://own-writer-1.test/");
    first->add(new CacheOwnWriterTest("read across fragments", Scenario::OPEN_AFTER_FRAGMENTS, Expect::READ_COMPLETE, LARGE_FILE,
                                      "http://own-writer-2.test/"));
    // An earlier, shorter alternate of the same URL sits first in the vector, where a request-based pick would land.
    first->add(new CacheTestHandler(SMALL_FILE / 2, "http://own-writer-3.test/"));
    first->add(new CacheOwnWriterTest("writer closed first, second alternate", Scenario::WRITER_CLOSED_FIRST, Expect::READ_COMPLETE,
                                      SMALL_FILE, "http://own-writer-3.test/"));
    first->add(new CacheOwnWriterTest("writer aborts after open", Scenario::WRITER_ABORTS_AFTER_OPEN, Expect::READ_ERROR,
                                      LARGE_FILE, "http://own-writer-4.test/"));
    first->add(new CacheOwnWriterTest("reader closes before the writer finishes", Scenario::READER_CLOSES_EARLY,
                                      Expect::WRITER_COMPLETE, LARGE_FILE, "http://own-writer-6.test/"));
    first->add(new CacheOwnWriterTest("open cancelled while waiting for the first fragment", Scenario::READER_CANCELS_OPEN,
                                      Expect::OPEN_CANCELLED, LARGE_FILE, "http://own-writer-7.test/"));
    // An aborted writer leaves only the earlier alternate, which the reader must not serve.
    first->add(new CacheTestHandler(SMALL_FILE, "http://own-writer-5.test/"));
    first->add(new CacheOwnWriterTest("writer aborts before open", Scenario::WRITER_ABORTS_BEFORE_OPEN, Expect::OPEN_NO_DOC,
                                      LARGE_FILE, "http://own-writer-5.test/"));
    first->add(new TerminalTest());
    this_ethread()->schedule_imm(first);
    delete this;
    return 0;
  }
};

} // end anonymous namespace

TEST_CASE("open_read_from_writer reads the writer's own object", "[cache][rww]")
{
  init_cache(256 * 1024 * 1024);
  cache_config_target_fragment_size = 1 * 1024 * 1024;
  // A plain RWW reader would give up on its first look while the writer has no fragment yet.
  cache_config_read_while_writer_max_retries = 0;
  // Free CacheVCs for real, so that ASan sees a reader touching the writer it outlived.
  cmd_disable_pfreelist = 1;

  this_ethread()->schedule_imm(new CacheOwnWriterCacheInit());
  this_ethread()->execute();
}
