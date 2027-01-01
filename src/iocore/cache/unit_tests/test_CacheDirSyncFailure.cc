/** @file

  Tests of a periodic cache directory sync whose writes to disk fail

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
#include "../P_CacheInternal.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
constexpr int  MIN_OBJECT_SIZE = 1000;       ///< Small, for a directory of several segments in the small test stripe.
constexpr int  MAX_WRITE       = 512 * 1024; ///< Small, so that the body of the directory takes several writes.
constexpr int  NEW_ENTRIES     = 500;
constexpr int  DELAY_MS        = 3600 * 1000; ///< Long, so that a sync goes on only when a test steps it.
constexpr int  MAX_RETRIES     = 3;           ///< Of a sync on the same copy, before it goes to the other.
constexpr auto POLL_INTERVAL   = HRTIME_MSECONDS(1);

enum class FailedWrite { HEADER, BODY, FOOTER };

struct FailureCase {
  char const *description;
  FailedWrite write;
  bool        landed;   ///< Whether the data reached the disk even though the write was reported as failed.
  bool        modified; ///< Whether the directory changes between the failure and the next sync.
};

constexpr FailureCase FAILURE_CASES[] = {
  {"header",                       FailedWrite::HEADER, false, true },
  {"body",                         FailedWrite::BODY,   false, true },
  {"body, then an idle stripe",    FailedWrite::BODY,   false, false},
  {"footer",                       FailedWrite::FOOTER, false, true },
  {"footer, written all the same", FailedWrite::FOOTER, true,  true },
};

struct FreeDeleter {
  void
  operator()(char *p) const
  {
    ats_free(p);
  }
};
using Buffer = std::unique_ptr<char, FreeDeleter>;

/** Syncs a directory one write at a time, looking after each at what a restart would find on disk.
 *
 * The rule under test is that there is always a complete copy to find.
 */
class CacheDirSyncFailureTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(gnstripes >= 1);
    _stripe    = gstripes[0];
    _headerlen = ROUND_TO_STORE_BLOCK(sizeof(StripeHeaderFooter));

    cache_config_dir_sync_delay     = DELAY_MS;
    cache_config_dir_sync_frequency = DELAY_MS / 1000;
    cache_config_dir_sync_max_write = MAX_WRITE;
    REQUIRE(_stripe->dirlen() > 3 * MAX_WRITE);
    REQUIRE(_stripe->directory.segments >= 3);
    _sync.stripe_indices = {0};
    _read_only_fd        = open("/dev/null", O_RDONLY);
    REQUIRE(_read_only_fd >= 0);

    for (FailureCase const &test : FAILURE_CASES) {
      add_case(test);
    }
    add_unwritable_copy_case();
    SET_HANDLER(&CacheDirSyncFailureTest::run);
    return this->run(EVENT_IMMEDIATE, nullptr);
  }

  int
  run(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    EThread *thread = this_ethread();
    {
      MUTEX_TRY_LOCK(sync_lock, _sync.mutex, thread);
      MUTEX_TRY_LOCK(stripe_lock, _stripe->mutex, thread);
      // The sync schedules its next step once a write has ended, so without one the write is still going on.
      if (sync_lock.is_locked() && stripe_lock.is_locked() && (_sync.trigger != nullptr || !_was_stepped)) {
        if (_steps.empty()) {
          if (_sync.trigger) {
            _sync.trigger->cancel_action();
            _sync.trigger = nullptr;
          }
          close(_read_only_fd);
          test_done();
          return EVENT_DONE;
        }
        auto action = std::move(_steps.front());
        _steps.pop_front();
        INFO(_description);
        action();
      }
    }
    thread->schedule_in(this, POLL_INTERVAL);
    return EVENT_DONE;
  }

private:
  void
  add_case(FailureCase const &test)
  {
    _steps.push_back([this, test] {
      _description = test.description;
      _stripe->clear_dir();
      _stripe->dir_sync_in_progress = false;
      _complete_copies.clear();
      modify_directory();
    });
    // Two syncs, so that there are two copies and the next one has to replace one of them.
    add_sync();
    _steps.push_back([this] { modify_directory(); });
    add_sync();
    _steps.push_back([this, test] {
      _good_serial = _stripe->directory.header->sync_serial;
      modify_directory();
      add_failing_sync(test);
    });
  }

  /// Syncs until all is written, with a check after each write.
  void
  add_sync()
  {
    _steps.push_back([this] {
      step();
      REQUIRE(_sync.trigger == nullptr); // Waiting for a write.
      _complete_copies.emplace_back(_stripe->directory.raw_dir, _stripe->dirlen());
      continue_sync();
    });
  }

  void
  continue_sync()
  {
    _steps.push_front([this] {
      if (_complete_copies.size() > 1) {
        check_restart_finds_complete_copy();
      }
      step();
      if (_sync.trigger == nullptr) {
        continue_sync();
      } else {
        CHECK(!_stripe->dir_sync_in_progress);
        CHECK(read_restart_copy() == _complete_copies.back());
      }
    });
  }

  void
  add_failing_sync(FailureCase const &test)
  {
    _steps.push_front([this, test] {
      off_t const footer_pos = _stripe->dirlen() - _headerlen;
      bool const  is_next    = test.write == FailedWrite::HEADER ? _sync.writepos == 0 :
                               test.write == FailedWrite::BODY   ? _sync.writepos > _headerlen :
                                                                   _sync.writepos == footer_pos;
      if (!is_next) {
        step();
        add_failing_sync(test);
        return;
      }

      step_with_failing_write();

      _steps.push_front([this, test, footer_pos] {
        CHECK(_sync.writepos == 0);
        uint32_t const serial = _stripe->directory.header->sync_serial;
        CHECK(serial == _good_serial + 1);
        if (test.landed) {
          off_t const pos = _stripe->skip + ((serial & 1) ? _stripe->dirlen() : 0) + footer_pos;
          REQUIRE(pwrite(_stripe->fd, _sync.buf + footer_pos, _headerlen, pos) == _headerlen);
          _complete_copies.emplace_back(_sync.buf, _stripe->dirlen());
        }
        check_restart_finds_complete_copy();
        if (test.modified) {
          modify_directory();
        } else {
          REQUIRE(_stripe->directory.header->dirty == 0);
        }

        // Before the steps of the next case.
        std::deque<std::function<void()>> next_cases;
        next_cases.swap(_steps);
        add_sync();
        for (auto &next : next_cases) {
          _steps.push_back(std::move(next));
        }
      });
    });
  }

  // One of the copies cannot be written at all. The syncs that retry it must stop in the end, and replace the other copy
  // rather than leave it to grow old. A sync that succeeds allows the next one its retries again.
  void
  add_unwritable_copy_case()
  {
    _steps.push_back([this] {
      _description = "unwritable copy";
      _stripe->clear_dir();
      _stripe->dir_sync_in_progress = false;
      _complete_copies.clear();
      modify_directory();
    });
    add_sync();
    _steps.push_back([this] { modify_directory(); });
    add_sync();
    for (int round = 0; round < 2; ++round) {
      _steps.push_back([this] {
        _good_serial = _stripe->directory.header->sync_serial;
        modify_directory();
      });
      for (int failures = 1; failures <= 1 + MAX_RETRIES; ++failures) {
        _steps.push_back([this] { step_with_failing_write(); });
        _steps.push_back([this, failures] {
          CAPTURE(failures);
          CHECK(_stripe->directory.header->sync_serial == _good_serial + 1);
          check_restart_finds_complete_copy();
        });
      }
      _steps.push_back([this] {
        step();
        CHECK(_stripe->directory.header->sync_serial == _good_serial + 2);
        _complete_copies = {std::string(_stripe->directory.raw_dir, _stripe->dirlen())};
        continue_sync();
      });
    }
  }

  void
  step_with_failing_write()
  {
    // The write takes the descriptor with it, so only this one fails.
    int const fd = _stripe->fd;
    _stripe->fd  = _read_only_fd;
    step();
    _stripe->fd = fd;
  }

  /// Goes on to the next write, or to the end of the sync. The copy before the first write takes a step per segment.
  void
  step()
  {
    _was_stepped = true;
    do {
      _sync.handleEvent(EVENT_INTERVAL, nullptr);
    } while (_sync.next_segment >= 0 && _sync.next_segment < _stripe->directory.segments);
  }

  void
  modify_directory()
  {
    StripeHeaderFooter *header = _stripe->directory.header;
    for (int i = 0; i < NEW_ENTRIES; ++i) {
      CacheKey key;
      rand_CacheKey(&key);
      Dir dir;
      dir_clear(&dir);
      dir_set_offset(&dir, _stripe->offset_to_vol_offset(header->write_pos));
      dir_set_phase(&dir, header->phase);
      dir_set_head(&dir, true);
      header->agg_pos = header->write_pos += CACHE_BLOCK_SIZE;
      _stripe->directory.insert(&key, _stripe, &dir);
    }
    REQUIRE(header->dirty == 1);
  }

  /// Reads the copy that StripeSM::handle_header_read() would choose, or nothing if it would clear the cache.
  std::string
  read_restart_copy()
  {
    size_t const dirlen = _stripe->dirlen();
    std::string  copies[2];
    uint32_t     serials[2];
    bool         is_whole[2];
    for (int i = 0; i < 2; ++i) {
      Buffer buf{static_cast<char *>(ats_memalign(ats_pagesize(), dirlen))};
      REQUIRE(pread(_stripe->fd, buf.get(), dirlen, _stripe->skip + i * dirlen) == static_cast<ssize_t>(dirlen));
      serials[i]  = reinterpret_cast<StripeHeaderFooter *>(buf.get())->sync_serial;
      is_whole[i] = serials[i] == reinterpret_cast<StripeHeaderFooter *>(buf.get() + dirlen - _headerlen)->sync_serial;
      copies[i].assign(buf.get(), dirlen);
    }
    if (is_whole[0] && (serials[0] >= serials[1] || !is_whole[1])) {
      return copies[0];
    }
    return is_whole[1] ? copies[1] : std::string{};
  }

  void
  check_restart_finds_complete_copy()
  {
    std::string const found = read_restart_copy();
    CHECK(!found.empty());
    if (!found.empty()) {
      bool const is_complete = std::find(_complete_copies.begin(), _complete_copies.end(), found) != _complete_copies.end();
      CHECK(is_complete);
    }
  }

  CacheSync                         _sync;
  StripeSM                         *_stripe       = nullptr;
  off_t                             _headerlen    = 0;
  int                               _read_only_fd = -1;
  bool                              _was_stepped  = false;
  uint32_t                          _good_serial  = 0; ///< Of the last sync before the one that fails.
  std::string                       _description;
  std::vector<std::string>          _complete_copies; ///< What the syncs of a case meant to write.
  std::deque<std::function<void()>> _steps;           ///< Run one at a time, each once the write before it has ended.
};

} // namespace

TEST_CASE("CacheDirSyncFailure", "[cache][dir_sync]")
{
  REQUIRE(RecSetRecordInt("proxy.config.cache.min_average_object_size", MIN_OBJECT_SIZE, REC_SOURCE_EXPLICIT) == REC_ERR_OKAY);
  init_cache(0);

  auto test = std::make_unique<CacheDirSyncFailureTest>();
  this_ethread()->schedule_imm(test.get());
  this_thread()->execute();
}
