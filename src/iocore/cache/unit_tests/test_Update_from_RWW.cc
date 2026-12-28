/** @file

  Header-only updates of an object that had a writer when its alternate was read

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

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

using namespace std::literals;

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

constexpr int64_t NO_OLD_BODY       = 0;         ///< The object is not in the cache before the write.
constexpr int64_t RESIDENT_BODY     = 10 * 1024; ///< Stored in one fragment, together with the headers.
constexpr int64_t FRAGMENTED_BODY   = 3 * 1024 * 1024;
constexpr int64_t LONGER_BODY       = 8 * 1024 * 1024;
constexpr int64_t NEW_BODY          = 5 * 1024 * 1024;
constexpr int64_t FRAGMENT_SIZE     = 1024 * 1024;
constexpr bool    LENGTH_KNOWN      = true;  ///< The writer states the body length when it starts.
constexpr bool    LENGTH_UNKNOWN    = false; ///< The writer learns the body length at the end, as for a chunked response.
constexpr bool    WRITE_COMPLETES   = true;
constexpr bool    WRITE_ABORTS      = false;
constexpr bool    HEADERS_UPDATED   = true;  ///< The stored alternate has the headers of the later update.
constexpr bool    HEADERS_KEPT      = false; ///< The update was dropped, because the body it was for is gone.
constexpr int     WRITER_ABORTED    = 100;   ///< Any error code other than -1 makes the close an abort.
constexpr auto    REVALIDATED_FIELD = "X-Revalidated"sv;

/// Which alternate the header-only update names.
enum class UpdateOf {
  NEW_BODY, ///< The one the attached reader got from the writer.
  OLD_BODY, ///< The one the writer replaces, as a reader that came before the writer has it.
};

/// A write that a reader attaches to, and what a header-only update after it has to leave stored.
struct AttachedUpdateCase {
  char const *description;         ///< What the case exercises.
  int64_t     old_body;            ///< Length of the body the writer replaces.
  bool        is_length_known;     ///< Whether the writer states its length up front.
  bool        is_write_completed;  ///< Whether the writer finishes or aborts.
  UpdateOf    update_of;           ///< The alternate the update is based on.
  int64_t     expected_body;       ///< Length of the body in the cache afterwards.
  bool        has_updated_headers; ///< Whether the update applies to that body.
};

constexpr std::array<AttachedUpdateCase, 10> CASES{
  {
   {"new object, length unknown", NO_OLD_BODY, LENGTH_UNKNOWN, WRITE_COMPLETES, UpdateOf::NEW_BODY, NEW_BODY, HEADERS_UPDATED},
   {"fragmented body replaced", FRAGMENTED_BODY, LENGTH_KNOWN, WRITE_COMPLETES, UpdateOf::NEW_BODY, NEW_BODY, HEADERS_UPDATED},
   {"fragmented body replaced, length unknown", FRAGMENTED_BODY, LENGTH_UNKNOWN, WRITE_COMPLETES, UpdateOf::NEW_BODY, NEW_BODY,
     HEADERS_UPDATED},
   {"fragmented body, replacement aborted", FRAGMENTED_BODY, LENGTH_KNOWN, WRITE_ABORTS, UpdateOf::NEW_BODY, FRAGMENTED_BODY,
     HEADERS_KEPT},
   {"longer body replaced", LONGER_BODY, LENGTH_KNOWN, WRITE_COMPLETES, UpdateOf::NEW_BODY, NEW_BODY, HEADERS_UPDATED},
   {"longer body, replacement aborted", LONGER_BODY, LENGTH_KNOWN, WRITE_ABORTS, UpdateOf::NEW_BODY, LONGER_BODY, HEADERS_KEPT},
   {"resident body replaced", RESIDENT_BODY, LENGTH_KNOWN, WRITE_COMPLETES, UpdateOf::NEW_BODY, NEW_BODY, HEADERS_UPDATED},
   {"resident body, replacement aborted", RESIDENT_BODY, LENGTH_KNOWN, WRITE_ABORTS, UpdateOf::NEW_BODY, RESIDENT_BODY,
     HEADERS_KEPT},
   {"replaced body updated", FRAGMENTED_BODY, LENGTH_KNOWN, WRITE_COMPLETES, UpdateOf::OLD_BODY, NEW_BODY, HEADERS_KEPT},
   {"body updated after an aborted replacement", FRAGMENTED_BODY, LENGTH_KNOWN, WRITE_ABORTS, UpdateOf::OLD_BODY, FRAGMENTED_BODY,
     HEADERS_UPDATED},
   }
};

/** Runs one case, a step at a time.

    Every step starts after the cache has finished with the writer of the step before, so that only the attached reader ever sees
    a write in progress.
 */
class AttachedUpdateTest : public CacheTestHandler
{
public:
  AttachedUpdateTest(AttachedUpdateCase const &test, std::string url) : _test(test), _url(std::move(url))
  {
    SET_HANDLER(&AttachedUpdateTest::start_test);
  }

  int
  start_test(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    SET_HANDLER(&AttachedUpdateTest::next_step);
    _attached_info.create();
    if (_test.old_body == NO_OLD_BODY) {
      _start_replacement();
    } else {
      _step = Step::STORE_OLD;
      _start_writer(_test.old_body, nullptr);
    }
    return 0;
  }

  /// Waits for the last writer to leave the cache, then starts the step after it.
  int
  next_step(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    {
      MUTEX_TRY_LOCK(lock, _stripe->mutex, this_ethread());
      if (!lock.is_locked() || _stripe->open_read(&_first_key) != nullptr) {
        this_ethread()->schedule_in(this, HRTIME_MSECONDS(5));
        return 0;
      }
    }
    switch (_step) {
    case Step::STORE_OLD:
      _step = Step::READ_OLD;
      _start_reader();
      break;
    case Step::REPLACE:
      _step = Step::UPDATE;
      _start_writer(0, _test.update_of == UpdateOf::NEW_BODY ? &_attached_info : &_old_info);
      break;
    case Step::UPDATE:
      _step = Step::VERIFY;
      _start_reader();
      break;
    default:
      REQUIRE(false);
    }
    return 0;
  }

  void
  handle_cache_event(int event, CacheTestBase *base) override
  {
    CAPTURE(_test.description, event, static_cast<int>(_step));
    switch (_step) {
    case Step::STORE_OLD:
      _store_old(event);
      break;
    case Step::READ_OLD:
      REQUIRE(event == CACHE_EVENT_OPEN_READ);
      _old_info.create();
      _old_info.copy(&base->vc->alternate);
      _close(_rt);
      _start_replacement();
      break;
    case Step::REPLACE:
      if (base == _rt) {
        _attach(event);
      } else {
        _replace(event);
      }
      break;
    case Step::UPDATE:
      REQUIRE(event == CACHE_EVENT_OPEN_WRITE);
      static_cast<CacheWriteTest *>(_wt)->info.response_get()->value_set(REVALIDATED_FIELD, "1"sv);
      _wt->vc->set_http_info(&static_cast<CacheWriteTest *>(_wt)->info);
      _finish_writer();
      break;
    case Step::VERIFY:
      _verify(event);
      break;
    }
  }

private:
  enum class Step {
    STORE_OLD, ///< Store the body that is to be replaced.
    READ_OLD,  ///< Get the alternate the replacement names.
    REPLACE,   ///< Write the new body, with a reader attached part way.
    UPDATE,    ///< Update the headers of one of the alternates.
    VERIFY,    ///< Read what the cache has now.
  };

  void
  _start_writer(int64_t size, HTTPInfo *old_info)
  {
    auto *writer  = new CacheWriteTest(size, this, _url.c_str());
    writer->mutex = this->mutex;
    if (old_info != nullptr) {
      writer->old_info.copy(old_info);
    }
    _wt = writer;
    this_ethread()->schedule_imm(writer);
  }

  void
  _start_reader()
  {
    _rt        = new CacheReadTest(0, this, _url.c_str());
    _rt->mutex = this->mutex;
    this_ethread()->schedule_imm(_rt);
  }

  void
  _start_replacement()
  {
    _step = Step::REPLACE;
    _start_writer(NEW_BODY, _old_info.valid() ? &_old_info : nullptr);
  }

  static void
  _close(CacheTestBase *&base, int error = -1)
  {
    base->close(error);
    base = nullptr;
  }

  void
  _finish_writer(int error = -1)
  {
    _stripe    = _wt->vc->stripe;
    _first_key = _wt->vc->first_key;
    _close(_wt, error);
    this_ethread()->schedule_imm(this);
  }

  void
  _store_old(int event)
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      _wt->do_io_write();
      break;
    case VC_EVENT_WRITE_READY:
      _wt->reenable();
      break;
    default:
      REQUIRE(event == VC_EVENT_WRITE_COMPLETE);
      _finish_writer();
    }
  }

  void
  _replace(int event)
  {
    switch (event) {
    case CACHE_EVENT_OPEN_WRITE:
      _wt->do_io_write(_test.is_length_known ? NEW_BODY : INT64_MAX);
      break;
    case VC_EVENT_WRITE_READY:
      if (!_is_attached && _wt->vc->fragment > 0) {
        // The writer stays idle until the reader has its alternate.
        if (_rt == nullptr) {
          _start_reader();
        }
        break;
      }
      if (_wt->vio->ndone == NEW_BODY) {
        _wt->vio->nbytes = NEW_BODY;
      }
      _wt->reenable();
      break;
    default:
      REQUIRE(event == VC_EVENT_WRITE_COMPLETE);
      REQUIRE(_is_attached);
      _finish_writer();
    }
  }

  void
  _attach(int event)
  {
    if (event == CACHE_EVENT_OPEN_READ_RWW) {
      return; // The open has found the writer and is not finished.
    }
    REQUIRE(event == CACHE_EVENT_OPEN_READ);
    CHECK(_rt->vc->alternate.object_key_get() == _wt->vc->earliest_key);
    _attached_info.copy(&_rt->vc->alternate);
    _close(_rt);
    _is_attached = true;
    if (_test.is_write_completed) {
      _wt->reenable();
    } else {
      _finish_writer(WRITER_ABORTED);
    }
  }

  void
  _verify(int event)
  {
    switch (event) {
    case CACHE_EVENT_OPEN_READ: {
      CacheHTTPInfo &stored = _rt->vc->alternate;
      CHECK(_rt->vc->vector.count() == 1);
      CHECK(stored.object_size_get() == _test.expected_body);
      CHECK((stored.response_get()->field_find(REVALIDATED_FIELD) != nullptr) == _test.has_updated_headers);
      _rt->do_io_read(_test.expected_body);
      break;
    }
    case VC_EVENT_READ_READY:
      _rt->reenable();
      break;
    default:
      CHECK(event == VC_EVENT_READ_COMPLETE);
      _close(_rt);
      _old_info.destroy();
      _attached_info.destroy();
      delete this;
    }
  }

  AttachedUpdateCase const &_test;
  std::string               _url; ///< Keeps the cases apart in the one cache.
  Step                      _step{Step::STORE_OLD};
  HTTPInfo                  _old_info;           ///< The alternate the writer replaces, if there is one.
  HTTPInfo                  _attached_info;      ///< The alternate as the attached reader got it.
  bool                      _is_attached{false}; ///< Whether the reader has got its alternate.
  StripeSM                 *_stripe{nullptr};    ///< Where the object is stored.
  CryptoHash                _first_key;          ///< The key the open directory has the object's writers under.
};

class AttachedUpdateInit : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    auto make_test = [](size_t i) { return new AttachedUpdateTest(CASES[i], "http://www.rwwu" + std::to_string(i) + ".com/"); };

    auto *first = make_test(0);
    for (size_t i = 1; i < CASES.size(); ++i) {
      first->add(make_test(i));
    }
    first->add(new TerminalTest);
    this_ethread()->schedule_imm(first);
    delete this;
    return 0;
  }
};

} // end anonymous namespace

TEST_CASE("A header update based on a write in progress keeps the body and its length together", "[cache]")
{
  init_cache(256 * 1024 * 1024);
  cache_config_target_fragment_size = FRAGMENT_SIZE;

  this_ethread()->schedule_imm(new AttachedUpdateInit);
  this_thread()->execute();
}
