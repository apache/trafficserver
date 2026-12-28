/** @file

  Tests that the bodies of the alternates of an object end where they should.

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

#include <algorithm>
#include <cstring>
#include <deque>
#include <string>
#include <utility>

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr int64_t EMPTY       = 0;
constexpr int64_t SMALL       = 2 * 1024;        ///< Is stored in the head.
constexpr int64_t LARGE       = 2 * 1024 * 1024; ///< Has several fragments, and the last is not full.
constexpr int64_t FULL_BLOCKS = -1;              ///< Has several fragments, and the last is as large as the others.

constexpr bool KNOWN   = true;  ///< The cache is told the length before it gets the body.
constexpr bool UNKNOWN = false; ///< The body ends where the writer closes it.

constexpr int64_t    WRITE_SIZE     = 32 * 1024; ///< Is less than a fragment, so that a large object gets several.
constexpr ink_hrtime RETRY_INTERVAL = HRTIME_MSECONDS(5);
constexpr int        MAX_RETRIES    = 2000;

struct LengthCase {
  char const *description;     ///< What the case exercises.
  int64_t     first_size;      ///< The body of the alternate that is stored first.
  int64_t     second_size;     ///< The body of the one that is added.
  bool        is_length_known; ///< Of the second body.
};

constexpr LengthCase CASES[] = {
  {"empty after small",                        SMALL, EMPTY,       KNOWN  },
  {"empty after large",                        LARGE, EMPTY,       KNOWN  },
  {"small after empty",                        EMPTY, SMALL,       KNOWN  },
  {"large after empty",                        EMPTY, LARGE,       KNOWN  },
  {"large after small",                        SMALL, LARGE,       KNOWN  },
  {"large of unknown length after small",      SMALL, LARGE,       UNKNOWN},
  {"full blocks after small",                  SMALL, FULL_BLOCKS, KNOWN  },
  {"full blocks, unknown length, after small", SMALL, FULL_BLOCKS, UNKNOWN},
  {"full blocks, unknown length, after large", LARGE, FULL_BLOCKS, UNKNOWN},
};

/// What is done with one alternate.
struct Step {
  LengthCase const *test;
  std::string       url;
  char const       *content_type;
  int64_t           size;
  bool              is_length_known;
  bool              is_write;
};

/// Writes both alternates of each case and reads them to the end, one after the other.
class BodyLengths : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */) override
  {
    for (LengthCase const &test : CASES) {
      std::string const url = "http://length.example.com/" + std::to_string(&test - CASES);
      int64_t const     second_size =
        test.second_size == FULL_BLOCKS ? 2 * (cache_config_target_fragment_size - int64_t{sizeof(Doc)}) : test.second_size;
      for (bool is_write : {true, false}) {
        _steps.push_back({&test, url, "text/html;charset=utf-8", test.first_size, KNOWN, is_write});
        _steps.push_back({&test, url, "image/jpeg", second_size, test.is_length_known, is_write});
      }
    }
    SET_HANDLER(&BodyLengths::_next);
    this_ethread()->schedule_imm(this);
    return EVENT_DONE;
  }

private:
  int
  _next(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
  {
    if (_steps.empty()) {
      TEST_DONE();
      delete this;
      return EVENT_DONE;
    }
    Step const &step = _steps.front();
    _info.create();
    build_hdrs(_info, step.url.c_str(), step.content_type);
    _key    = generate_key(_info);
    _buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_32K);
    _reader = _buffer->alloc_reader();
    _n_done = 0;
    if (step.is_write) {
      SET_HANDLER(&BodyLengths::_write);
      this->_fill();
      cacheProcessor.open_write(this, &_key, nullptr);
    } else {
      SET_HANDLER(&BodyLengths::_read);
      cacheProcessor.open_read(this, &_key, static_cast<CacheHTTPHdr *>(_info.request_get()), &_params);
    }
    return EVENT_DONE;
  }

  int
  _write(int event, void *data)
  {
    Step const &step = _steps.front();
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      _vc = static_cast<CacheVC *>(data);
      _vc->set_http_info(&_info);
      _vio = _vc->do_io_write(this, step.is_length_known ? step.size : INT64_MAX, _reader);
      return EVENT_CONT;
    case CACHE_EVENT_OPEN_WRITE_FAILED:
      return this->_retry();
    case VC_EVENT_WRITE_READY:
      if (this->_fill()) {
        _vio->reenable();
        return EVENT_CONT;
      }
      if (step.is_length_known) {
        return EVENT_CONT;
      }
      break;
    default: {
      CAPTURE(step.test->description, step.size);
      CHECK(event == VC_EVENT_WRITE_COMPLETE);
    }
    }
    return this->_finish();
  }

  int
  _read(int event, void *data)
  {
    Step const &step = _steps.front();
    switch (event) {
    case CACHE_EVENT_OPEN_READ:
      _vc  = static_cast<CacheVC *>(data);
      _vio = _vc->do_io_read(this, INT64_MAX, _buffer);
      return EVENT_CONT;
    case CACHE_EVENT_OPEN_READ_RWW:
      return EVENT_CONT;
    case CACHE_EVENT_OPEN_READ_FAILED:
      return this->_retry(); // The last writer may not be done yet.
    case VC_EVENT_READ_READY:
      this->_check();
      _vio->reenable();
      return EVENT_CONT;
    default:
      this->_check();
      CAPTURE(step.test->description, step.size);
      CHECK(event == VC_EVENT_EOS);
      CHECK(_n_done == step.size);
      return this->_finish();
    }
  }

  bool
  _fill()
  {
    int64_t const n  = _buffer->write(GLOBAL_DATA + _n_done, std::min(_steps.front().size - _n_done, WRITE_SIZE));
    _n_done         += n;
    return n > 0;
  }

  void
  _check()
  {
    int64_t const size = _steps.front().size;
    while (_reader->block_read_avail() > 0) {
      auto const    view = _reader->block_read_view();
      int64_t const n    = view.size();
      if (_n_done + n <= size) {
        CHECK(std::memcmp(view.data(), GLOBAL_DATA + _n_done, n) == 0);
      }
      _n_done += n;
      _reader->consume(n);
    }
  }

  int
  _retry()
  {
    REQUIRE(++_n_retries < MAX_RETRIES);
    this->_clear();
    this_ethread()->schedule_in(this, RETRY_INTERVAL);
    return EVENT_DONE;
  }

  int
  _finish()
  {
    std::exchange(_vc, nullptr)->do_io_close();
    this->_clear();
    _n_retries = 0;
    _steps.pop_front();
    this_ethread()->schedule_imm(this);
    return EVENT_DONE;
  }

  void
  _clear()
  {
    _info.destroy();
    free_MIOBuffer(std::exchange(_buffer, nullptr));
    SET_HANDLER(&BodyLengths::_next);
  }

  std::deque<Step>       _steps;
  HTTPInfo               _info;
  HttpCacheKey           _key;
  MockHttpConfigAccessor _params;
  MIOBuffer             *_buffer    = nullptr;
  IOBufferReader        *_reader    = nullptr;
  CacheVC               *_vc        = nullptr;
  VIO                   *_vio       = nullptr;
  int64_t                _n_done    = 0; ///< Bytes of the body that were written or read.
  int                    _n_retries = 0;
};
} // end anonymous namespace

TEST_CASE("The body of each alternate ends where its writer ended it", "[cache]")
{
  init_cache(256 * 1024 * 1024);

  this_ethread()->schedule_imm(new BodyLengths);
  this_thread()->execute();
}
