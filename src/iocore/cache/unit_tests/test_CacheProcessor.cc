/** @file

  Tests of the cache through its public interface, CacheProcessor.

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

// current phase: Blue

#include "iocore/cache/Cache.h"
#include "tscore/CryptoHash.h"
#include "tscore/InkErrno.h"
#include "tscore/ink_error.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <future>
#include <string_view>

// The process setup shared by every cache test binary reads these.
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

// How long a test waits for the cache to answer before it gives up.
constexpr std::chrono::seconds ANSWER_TIMEOUT{30};

// Any error other than the default -1 makes do_io_close abort a write instead of committing it, as TSVConnAbort does.
constexpr int ABORT_ERROR = 0;

// Reads one key and records how the cache answered, for the test body to check.
class Reader : public Continuation
{
public:
  explicit Reader(CacheKey key);

  // Issues the read on an event thread.
  void start();

  // Blocks the test until the cache has answered.
  void wait_for_answer();

  int      answer = EVENT_NONE; ///< The event the cache answered the read with.
  intptr_t reason = 0;          ///< The error a failed read reported, as a negated cache errno.

private:
  int begin_read(int event, void *data);
  int handle_read(int event, void *data);

  CacheKey           _key;
  std::promise<void> _answered; // Fulfilled once the answer is recorded.
};

// Opens a write of one key and records how the cache answered, for the test body to check. The write is aborted so
// that nothing is committed.
class Writer : public Continuation
{
public:
  explicit Writer(CacheKey key);

  // Issues the open on an event thread.
  void start();

  // Blocks the test until the cache has answered.
  void wait_for_answer();

  int answer = EVENT_NONE; ///< The event the cache answered the open with.

private:
  int begin_open_write(int event, void *data);
  int handle_open_write(int event, void *data);

  CacheKey           _key;
  std::promise<void> _answered; // Fulfilled once the answer is recorded.
};

// Waits on an event thread for the cache to become ready. The readiness flag is written on an event thread without
// synchronization, so the test thread must not read it.
class CacheReadyWait : public Continuation
{
public:
  CacheReadyWait();

  // Issues the first readiness check on an event thread.
  void start();

  // Blocks the test until the cache is ready.
  void wait_for_ready();

private:
  int check_ready(int event, void *data);

  std::promise<void> _ready; // Fulfilled once the cache is ready.
};

void     start_cache();
void     wait_or_abort(std::promise<void> &done, char const *what);
CacheKey make_key(std::string_view name);

} // namespace

TEST_CASE("Reading a key that was never written fails", "[cache]")
{
  start_cache();

  Reader read{make_key("never written")};

  read.start();
  read.wait_for_answer();

  CHECK(read.answer == CACHE_EVENT_OPEN_READ_FAILED);
  CHECK(read.reason == -ECACHE_NO_DOC);
}

TEST_CASE("Opening a write of a key nobody is writing succeeds", "[cache]")
{
  start_cache();

  Writer write{make_key("not being written")};

  write.start();
  write.wait_for_answer();

  CHECK(write.answer == CACHE_EVENT_OPEN_WRITE);
}

namespace
{

Reader::Reader(CacheKey key) : Continuation(new_ProxyMutex()), _key(key)
{
  SET_HANDLER(&Reader::begin_read);
}

void
Reader::start()
{
  eventProcessor.schedule_imm(this);
}

void
Reader::wait_for_answer()
{
  wait_or_abort(_answered, "the read");
}

int
Reader::begin_read(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  SET_HANDLER(&Reader::handle_read);
  cacheProcessor.open_read(this, &_key);
  return EVENT_DONE;
}

int
Reader::handle_read(int event, void *data)
{
  answer = event;
  if (event == CACHE_EVENT_OPEN_READ) {
    static_cast<CacheVConnection *>(data)->do_io_close();
  } else {
    reason = reinterpret_cast<intptr_t>(data);
  }
  _answered.set_value();
  return EVENT_DONE;
}

Writer::Writer(CacheKey key) : Continuation(new_ProxyMutex()), _key(key)
{
  SET_HANDLER(&Writer::begin_open_write);
}

void
Writer::start()
{
  eventProcessor.schedule_imm(this);
}

void
Writer::wait_for_answer()
{
  wait_or_abort(_answered, "the open of the write");
}

int
Writer::begin_open_write(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  SET_HANDLER(&Writer::handle_open_write);
  cacheProcessor.open_write(this, &_key);
  return EVENT_DONE;
}

int
Writer::handle_open_write(int event, void *data)
{
  answer = event;
  if (event == CACHE_EVENT_OPEN_WRITE) {
    static_cast<CacheVConnection *>(data)->do_io_close(ABORT_ERROR);
  }
  _answered.set_value();
  return EVENT_DONE;
}

CacheReadyWait::CacheReadyWait() : Continuation(new_ProxyMutex())
{
  SET_HANDLER(&CacheReadyWait::check_ready);
}

void
CacheReadyWait::start()
{
  eventProcessor.schedule_imm(this);
}

void
CacheReadyWait::wait_for_ready()
{
  wait_or_abort(_ready, "cache startup");
}

int
CacheReadyWait::check_ready(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  if (!CacheProcessor::IsCacheReady(CACHE_FRAG_TYPE_NONE)) {
    this_ethread()->schedule_in(this, HRTIME_MSECONDS(10));
    return EVENT_DONE;
  }
  _ready.set_value();
  return EVENT_DONE;
}

// The cache can be started only once per process, so every test calls this and only the first one starts it.
void
start_cache()
{
  static bool is_started = false;

  if (!is_started) {
    ink_cache_init(ts::ModuleVersion(1, 0, ts::ModuleVersion::PRIVATE));
    cacheProcessor.start();

    CacheReadyWait ready;

    ready.start();
    ready.wait_for_ready();
    is_started = true;
  }
}

// A timeout aborts the process rather than failing the test: the work still pending would later call back into an
// object the failed test has already destroyed.
void
wait_or_abort(std::promise<void> &done, char const *what)
{
  if (done.get_future().wait_for(ANSWER_TIMEOUT) != std::future_status::ready) {
    ink_abort("%s did not finish within %lld seconds", what, static_cast<long long>(ANSWER_TIMEOUT.count()));
  }
}

CacheKey
make_key(std::string_view name)
{
  CacheKey key;

  CryptoContext().hash_immediate(key, name.data(), name.size());
  return key;
}

} // namespace
