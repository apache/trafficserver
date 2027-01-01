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

#include "iocore/cache/Cache.h"
#include "tscore/CryptoHash.h"
#include "tscore/InkErrno.h"
#include "tscore/ink_error.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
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

// How often the cache is checked for readiness while it starts.
constexpr ink_hrtime READY_CHECK_INTERVAL = HRTIME_MSECONDS(10);

// Any error other than the default -1 makes do_io_close abort a write instead of committing it, as TSVConnAbort does.
constexpr int ABORT_ERROR = 0;

// A string literal that can be a template argument, which std::string_view cannot because its members are private.
template <std::size_t N> struct FixedString {
  constexpr FixedString(char const (&text)[N]) { std::copy_n(text, N, chars); }

  char chars[N]; ///< The literal's characters, including its terminating null.
};

// One operation a test issues against the cache on one key. It records how the cache answered, for the test body to
// check. Description names the operation in the message when the cache fails to answer.
template <FixedString Description> class CacheOperation : public Continuation
{
public:
  // Issues the operation on an event thread.
  void start();

  // Blocks the test until the cache has answered.
  void wait_for_answer();

  int      answer = EVENT_NONE; ///< The event the cache answered the operation with.
  intptr_t reason = 0;          ///< The cache errno a failed operation reported; zero unless the operation failed.

protected:
  explicit CacheOperation(CacheKey key);

  // Records a successful event as the cache's answer and releases wait_for_answer. Called once, last: anything else
  // the subclass keeps from the answer must already be recorded, because the test body may read it as soon as this
  // returns.
  void record_answer(int event);

  // Records a failure event as the cache's answer, with the reason its data carries, and releases wait_for_answer.
  // The cache passes a failure's errno, negated, as the data. Called once, last, as record_answer is.
  void record_failure(int event, void *data);

  CacheKey _key; // The key the operation acts on.

private:
  std::promise<void> _answered; // Fulfilled once the answer is recorded.
};

// Opens a read of one key. A read that opens is closed straight away, without reading the object.
class Reader : public CacheOperation<"the read">
{
public:
  explicit Reader(CacheKey key);

private:
  int begin_read(int event, void *data);
  int handle_read(int event, void *data);
};

// Opens a write of one key and holds it open until the test aborts it, so that nothing is committed.
class Writer : public CacheOperation<"the open of the write">
{
public:
  explicit Writer(CacheKey key);

  // Aborts the write the open gave, on an event thread, and blocks the test until the abort has been issued. Does
  // nothing if the open failed.
  void abort();

private:
  int begin_open_write(int event, void *data);
  int handle_open_write(int event, void *data);
  int abort_write(int event, void *data);

  CacheVConnection  *_vc = nullptr; // The write the open gave, until it is aborted.
  std::promise<void> _aborted;      // Fulfilled once the abort has been issued.
};

// Removes one key.
class Remover : public CacheOperation<"the remove">
{
public:
  explicit Remover(CacheKey key);

private:
  int begin_remove(int event, void *data);
  int handle_remove(int event, void *data);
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
void     wait_for_cache_ready();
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
  CHECK(read.reason == ECACHE_NO_DOC);
}

TEST_CASE("Opening a write of a key nobody is writing succeeds", "[cache]")
{
  start_cache();

  Writer write{make_key("not being written")};

  write.start();
  write.wait_for_answer();
  write.abort();

  CHECK(write.answer == CACHE_EVENT_OPEN_WRITE);
}

TEST_CASE("Opening a write of a key someone else is writing fails", "[cache]")
{
  start_cache();

  CacheKey const key = make_key("being written");
  Writer         first{key};

  first.start();
  first.wait_for_answer();
  REQUIRE(first.answer == CACHE_EVENT_OPEN_WRITE);

  Writer second{key};

  second.start();
  second.wait_for_answer();
  second.abort();
  first.abort();

  CHECK(second.answer == CACHE_EVENT_OPEN_WRITE_FAILED);
  CHECK(second.reason == ECACHE_DOC_BUSY);
}

TEST_CASE("Removing a key that was never written fails", "[cache]")
{
  start_cache();

  Remover remove{make_key("never written, never removed")};

  remove.start();
  remove.wait_for_answer();

  CHECK(remove.answer == CACHE_EVENT_REMOVE_FAILED);
  CHECK(remove.reason == ECACHE_NO_DOC);
}

namespace
{

template <FixedString Description>
CacheOperation<Description>::CacheOperation(CacheKey key) : Continuation(new_ProxyMutex()), _key(key)
{
}

template <FixedString Description>
void
CacheOperation<Description>::start()
{
  eventProcessor.schedule_imm(this);
}

template <FixedString Description>
void
CacheOperation<Description>::wait_for_answer()
{
  wait_or_abort(_answered, Description.chars);
}

template <FixedString Description>
void
CacheOperation<Description>::record_answer(int event)
{
  answer = event;
  _answered.set_value();
}

template <FixedString Description>
void
CacheOperation<Description>::record_failure(int event, void *data)
{
  reason = -reinterpret_cast<intptr_t>(data);
  record_answer(event);
}

Reader::Reader(CacheKey key) : CacheOperation(key)
{
  SET_HANDLER(&Reader::begin_read);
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
  if (event == CACHE_EVENT_OPEN_READ) {
    static_cast<CacheVConnection *>(data)->do_io_close();
    record_answer(event);
  } else {
    record_failure(event, data);
  }
  return EVENT_DONE;
}

Writer::Writer(CacheKey key) : CacheOperation(key)
{
  SET_HANDLER(&Writer::begin_open_write);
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
  if (event == CACHE_EVENT_OPEN_WRITE) {
    // Set before the answer is recorded, so the test thread never changes the handler while this one may still run.
    _vc = static_cast<CacheVConnection *>(data);
    SET_HANDLER(&Writer::abort_write);
    record_answer(event);
  } else {
    record_failure(event, data);
  }
  return EVENT_DONE;
}

void
Writer::abort()
{
  if (_vc == nullptr) {
    return;
  }
  eventProcessor.schedule_imm(this);
  wait_or_abort(_aborted, "the abort of the write");
}

int
Writer::abort_write(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  _vc->do_io_close(ABORT_ERROR);
  _vc = nullptr;
  _aborted.set_value();
  return EVENT_DONE;
}

Remover::Remover(CacheKey key) : CacheOperation(key)
{
  SET_HANDLER(&Remover::begin_remove);
}

int
Remover::begin_remove(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  SET_HANDLER(&Remover::handle_remove);
  cacheProcessor.remove(this, &_key);
  return EVENT_DONE;
}

int
Remover::handle_remove(int event, void *data)
{
  if (event == CACHE_EVENT_REMOVE_FAILED) {
    record_failure(event, data);
  } else {
    record_answer(event);
  }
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
    this_ethread()->schedule_in(this, READY_CHECK_INTERVAL);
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
    wait_for_cache_ready();
    is_started = true;
  }
}

void
wait_for_cache_ready()
{
  CacheReadyWait ready;

  ready.start();
  ready.wait_for_ready();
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
