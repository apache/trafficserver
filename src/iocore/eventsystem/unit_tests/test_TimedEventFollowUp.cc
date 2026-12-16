/** @file

  Catch2 unit tests for what a timed event schedules on its own event thread.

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

#define CATCH_CONFIG_THREAD_SAFE_ASSERTIONS
#include "inkevent_test_fixtures.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using inkevent_test::AtomicFlag;
using inkevent_test::EventProcessorListener;

CATCH_REGISTER_LISTENER(EventProcessorListener)

namespace
{

// With a tail handler that sleeps as long as it is asked, an event left in the local queue waits up to DELAY_FOR_RETRY
// (10 ms), or up to DELAY_FOR_IMMEDIATE (1 ms) when the loop left it there on purpose. This bound sits between the two,
// with room for a loaded or sanitized build.
constexpr ink_hrtime FOLLOW_UP_DELAY_MAX = HRTIME_MSECONDS(5);
constexpr int        FOLLOW_UP_TRIALS    = 20;
// Must match DELAY_FOR_IMMEDIATE in UnixEThread.cc: the most the poll may wait while the timed events have left immediate
// events in the local queue.
constexpr ink_hrtime IMMEDIATE_WAIT_MAX = HRTIME_MSECONDS(1);

// While the first timer bucket (events due within 5 ms) holds an event, the thread sleeps at most 2.5 ms and then fires everything
// in it, so a timer re-armed for 1 ms fires about every 2.5 ms. A loop that left it in the local queue would fire it only when the
// 10 ms sleep ended, on this otherwise idle thread. The bound on the median interval sits between the two with room for a loaded or
// sanitized build, and the median ignores the odd firing a busy host delays.
constexpr ink_hrtime REARM_INTERVAL            = HRTIME_MSECONDS(1);
constexpr int        REARM_COUNT               = 50;
constexpr ink_hrtime REARM_MEDIAN_INTERVAL_MAX = HRTIME_MSECONDS(8);

/** Sleeps for as long as the event loop asks unless another thread signals, as a net thread's poll does.

    The default tail handler does not sleep at all while the thread's local queue holds an event, which would hide
    a loop that leaves an event there when it goes to sleep.
*/
class SleepingTailHandler : public EThread::LoopTailHandler
{
public:
  /// How many times the thread has polled, counted when the wait starts.
  static inline std::atomic<uint64_t> polls{0};
  /// The timeout the thread asked the last poll for.
  static inline std::atomic<ink_hrtime> last_timeout{-1};

  int
  waitForActivity(ink_hrtime timeout) override
  {
    last_timeout.store(timeout, std::memory_order_relaxed);
    // Release, so that a reader who sees the new count also sees last_timeout.
    polls.fetch_add(1, std::memory_order_release);
    std::unique_lock<std::mutex> lock(this->_mutex);
    if (timeout > 0) {
      this->_cond.wait_for(lock, std::chrono::nanoseconds(timeout), [this] { return this->_signaled; });
    }
    this->_signaled = false;
    return 0;
  }

  void
  signalActivity() override
  {
    {
      std::lock_guard<std::mutex> lock(this->_mutex);
      this->_signaled = true;
    }
    this->_cond.notify_one();
  }

private:
  std::mutex              _mutex;
  std::condition_variable _cond;
  bool                    _signaled = false;
};

/// How many times StandingPoll has run, across every instance.
std::atomic<uint64_t> standing_poll_runs{0};

class InstallTailHandler : public Continuation
{
public:
  explicit InstallTailHandler(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&InstallTailHandler::on_event); }

  AtomicFlag done;

private:
  int
  on_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    // The thread keeps using the handler until the process exits, so it is never freed.
    this_ethread()->set_tail_handler(new SleepingTailHandler);
    this->done.set();
    return EVENT_DONE;
  }
};

/// The event thread the tests run on, once its tail handler is in place.
EThread *
test_thread()
{
  static EThread *thread = [] {
    EThread *t = eventProcessor.thread_group[ET_CALL]._thread[0];
    // Static, so that a failed wait below cannot leave the event pointing at a destroyed continuation.
    static InstallTailHandler install{new_ProxyMutex()};
    t->schedule_imm(&install);
    REQUIRE(install.done.wait_until_set());
    return t;
  }();
  return thread;
}

class FollowUp : public Continuation
{
public:
  explicit FollowUp(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&FollowUp::on_event); }

  std::atomic<ink_hrtime> ran_at{0};
  std::atomic<uint64_t>   polls_at_run{0};
  std::atomic<ink_hrtime> last_timeout_at_run{-1};
  std::atomic<uint64_t>   poll_runs_at_run{0};
  AtomicFlag              done;

private:
  int
  on_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    this->ran_at.store(ink_get_hrtime(), std::memory_order_relaxed);
    this->polls_at_run.store(SleepingTailHandler::polls.load(std::memory_order_relaxed), std::memory_order_relaxed);
    this->last_timeout_at_run.store(SleepingTailHandler::last_timeout.load(std::memory_order_relaxed), std::memory_order_relaxed);
    this->poll_runs_at_run.store(standing_poll_runs.load(std::memory_order_relaxed), std::memory_order_relaxed);
    this->done.set();
    return EVENT_DONE;
  }
};

// A timed event that schedules an immediate event on its own thread, as a periodic task does when it hands work to
// another continuation.
class TimerSchedulingFollowUp : public Continuation
{
public:
  TimerSchedulingFollowUp(ProxyMutex *m, FollowUp &follow_up) : Continuation(m), follow_up(follow_up)
  {
    SET_HANDLER(&TimerSchedulingFollowUp::on_event);
  }

  std::atomic<ink_hrtime> fired_at{0};
  std::atomic<uint64_t>   polls_at_fire{0};
  std::atomic<uint64_t>   poll_runs_at_fire{0};

private:
  FollowUp &follow_up;

  int
  on_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    this->fired_at.store(ink_get_hrtime(), std::memory_order_relaxed);
    this->polls_at_fire.store(SleepingTailHandler::polls.load(std::memory_order_relaxed), std::memory_order_relaxed);
    this->poll_runs_at_fire.store(standing_poll_runs.load(std::memory_order_relaxed), std::memory_order_relaxed);
    this_ethread()->schedule_imm(&this->follow_up);
    return EVENT_DONE;
  }
};

// A timer that re-arms itself from its own handler for less than DELAY_FOR_RETRY.
class RearmingTimer : public Continuation
{
public:
  explicit RearmingTimer(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&RearmingTimer::on_event); }

  /// Read only once done is set, after the last firing.
  std::vector<ink_hrtime> fired_at;
  AtomicFlag              done;

private:
  int
  on_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    this->fired_at.push_back(ink_get_hrtime());
    if (static_cast<int>(this->fired_at.size()) < REARM_COUNT) {
      this_ethread()->schedule_in(this, REARM_INTERVAL);
    } else {
      this->done.set();
    }
    return EVENT_DONE;
  }
};

// A poll event that runs a few times, records the code it was called with each time, then cancels itself.
class CountingPoll : public Continuation
{
public:
  explicit CountingPoll(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&CountingPoll::on_event); }

  static constexpr int RUNS = 5;

  /// Read only once done is set, after the last run.
  std::vector<int> codes;
  AtomicFlag       done;

private:
  int
  on_event(int event, Event *e)
  {
    this->codes.push_back(event);
    if (static_cast<int>(this->codes.size()) == RUNS) {
      e->cancel();
      this->done.set();
    }
    return EVENT_DONE;
  }
};

// A timed event that starts a poll event on its own thread, so the poll lands in the local queue while the timed
// events run. The loop must still run it as a poll event after it sorts that queue again. This case passes on the old
// loop as well, which ran the poll one loop later; it guards that the extra sort keeps poll events running as polls.
class TimerStartingPoll : public Continuation
{
public:
  TimerStartingPoll(ProxyMutex *m, CountingPoll &poll) : Continuation(m), poll(poll) { SET_HANDLER(&TimerStartingPoll::on_event); }

private:
  CountingPoll &poll;

  int
  on_event(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
  {
    this_ethread()->schedule_every(&this->poll, -HRTIME_MSECONDS(1));
    return EVENT_DONE;
  }
};

// A poll event that stays on the thread until asked to stop, so that every turn has a poll event.
class StandingPoll : public Continuation
{
public:
  explicit StandingPoll(ProxyMutex *m) : Continuation(m) { SET_HANDLER(&StandingPoll::on_event); }

  std::atomic<bool> stop{false};
  AtomicFlag        running;
  AtomicFlag        stopped;

private:
  int
  on_event(int /* event ATS_UNUSED */, Event *e)
  {
    standing_poll_runs.fetch_add(1, std::memory_order_relaxed);
    this->running.set();
    if (this->stop.load()) {
      e->cancel();
      this->stopped.set();
    }
    return EVENT_DONE;
  }
};

} // namespace

TEST_CASE("An immediate event scheduled by a timed event runs without waiting out DELAY_FOR_RETRY", "[iocore][eventsystem]")
{
  EThread *thread = test_thread();

  std::vector<ink_hrtime> delays;
  for (int trial = 0; trial < FOLLOW_UP_TRIALS; ++trial) {
    // On the heap and freed only once the follow-up ran: if the wait fails they are leaked, not destroyed under events
    // the thread still holds.
    auto *follow_up = new FollowUp{new_ProxyMutex()};
    auto *timer     = new TimerSchedulingFollowUp{new_ProxyMutex(), *follow_up};
    thread->schedule_in(timer, HRTIME_MSECONDS(1));
    REQUIRE(follow_up->done.wait_until_set());
    delays.push_back(follow_up->ran_at.load() - timer->fired_at.load());
    delete timer;
    delete follow_up;
  }

  std::sort(delays.begin(), delays.end());
  ink_hrtime const median = delays[delays.size() / 2];
  INFO("median delay " << ink_hrtime_to_usec(median) << " us, slowest " << ink_hrtime_to_usec(delays.back()) << " us");
  CHECK(median < FOLLOW_UP_DELAY_MAX);
}

TEST_CASE("On a thread without poll events, an immediate event scheduled by a timed event runs after the thread polls",
          "[iocore][eventsystem]")
{
  // Network events that became ready while the timed events ran are taken in first. Running the immediate events
  // before that poll cut OpenSSL QUIC HTTP/3 throughput from origin by about three quarters in benchmarks: each
  // connection's timer hands off the work for the requests it read, and that work then ran ahead of the network reads
  // that became ready meanwhile.
  EThread *thread = test_thread();

  int ran_before_poll = 0;
  for (int trial = 0; trial < FOLLOW_UP_TRIALS; ++trial) {
    // On the heap and freed only once the follow-up ran: if the wait fails they are leaked, not destroyed under events
    // the thread still holds.
    auto *follow_up = new FollowUp{new_ProxyMutex()};
    auto *timer     = new TimerSchedulingFollowUp{new_ProxyMutex(), *follow_up};
    thread->schedule_in(timer, HRTIME_MSECONDS(1));
    REQUIRE(follow_up->done.wait_until_set());
    if (follow_up->polls_at_run.load() == timer->polls_at_fire.load()) {
      ++ran_before_poll;
    }
    delete timer;
    delete follow_up;
  }

  INFO(ran_before_poll << " of " << FOLLOW_UP_TRIALS << " follow-ups ran before the thread polled");
  CHECK(ran_before_poll == 0);
}

TEST_CASE("On a thread without poll events, the poll before an immediate event left by a timed event waits, but briefly",
          "[iocore][eventsystem]")
{
  // Not waiting at all would keep a thread on which some timer fires nearly every turn polling without pause. Once the
  // event ran, the next poll must again ask for longer than DELAY_FOR_IMMEDIATE.
  EThread *thread = test_thread();

  int        bad           = 0;
  ink_hrtime timeout_after = -1;
  for (int trial = 0; trial < FOLLOW_UP_TRIALS; ++trial) {
    // On the heap and freed only once the follow-up ran: if the wait fails they are leaked, not destroyed under events
    // the thread still holds.
    auto *follow_up = new FollowUp{new_ProxyMutex()};
    auto *timer     = new TimerSchedulingFollowUp{new_ProxyMutex(), *follow_up};
    thread->schedule_in(timer, HRTIME_MSECONDS(1));
    REQUIRE(follow_up->done.wait_until_set());
    uint64_t const   polls   = follow_up->polls_at_run.load() - timer->polls_at_fire.load();
    ink_hrtime const timeout = follow_up->last_timeout_at_run.load();
    if (polls != 1 || timeout <= 0 || timeout > IMMEDIATE_WAIT_MAX) {
      UNSCOPED_INFO("trial " << trial << ": " << polls << " polls, the last asked for " << ink_hrtime_to_usec(timeout) << " us");
      ++bad;
    }
    if (trial == FOLLOW_UP_TRIALS - 1) {
      // The thread polls again right after the follow-up ran, with nothing left in its queues.
      uint64_t const ran  = follow_up->polls_at_run.load();
      auto const     stop = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      while (SleepingTailHandler::polls.load() == ran && std::chrono::steady_clock::now() < stop) {
        std::this_thread::yield();
      }
      timeout_after = SleepingTailHandler::last_timeout.load();
    }
    delete timer;
    delete follow_up;
  }

  CHECK(bad == 0);
  INFO("the poll after the last follow-up asked for " << ink_hrtime_to_usec(timeout_after) << " us");
  CHECK(timeout_after > IMMEDIATE_WAIT_MAX);
}

TEST_CASE("A timer re-armed by its own event fires without waiting out the thread's sleep", "[iocore][eventsystem]")
{
  EThread *thread = test_thread();

  // On the heap and freed only once it stopped re-arming: if the wait fails it is leaked, not destroyed while armed.
  auto *timer = new RearmingTimer{new_ProxyMutex()};
  timer->fired_at.reserve(REARM_COUNT);
  thread->schedule_in(timer, REARM_INTERVAL);
  REQUIRE(timer->done.wait_until_set());

  std::vector<ink_hrtime> intervals;
  for (size_t i = 1; i < timer->fired_at.size(); ++i) {
    intervals.push_back(timer->fired_at[i] - timer->fired_at[i - 1]);
  }
  delete timer;
  std::sort(intervals.begin(), intervals.end());
  ink_hrtime const median = intervals[intervals.size() / 2];
  INFO("timer re-armed for " << ink_hrtime_to_msec(REARM_INTERVAL) << " ms: median interval " << ink_hrtime_to_usec(median)
                             << " us, longest " << ink_hrtime_to_usec(intervals.back()) << " us");
  CHECK(median < REARM_MEDIAN_INTERVAL_MAX);
}

TEST_CASE("A poll event a timed event starts still runs as a poll event", "[iocore][eventsystem]")
{
  EThread *thread = test_thread();

  // On the heap and freed only once the poll cancelled itself: if the wait fails they are leaked instead.
  auto *poll  = new CountingPoll{new_ProxyMutex()};
  auto *timer = new TimerStartingPoll{new_ProxyMutex(), *poll};
  thread->schedule_in(timer, HRTIME_MSECONDS(1));
  REQUIRE(poll->done.wait_until_set());
  CHECK(poll->codes == std::vector<int>(CountingPoll::RUNS, EVENT_POLL));
  delete timer;
  delete poll;
}

TEST_CASE("On a thread with poll events, an immediate event scheduled by a timed event runs before the thread polls",
          "[iocore][eventsystem]")
{
  // Http2ConnectionState's FINI wait was written for this order on such threads.
  EThread *thread = test_thread();

  // Freed only once it cancelled itself: if a wait fails it is leaked, not destroyed while the thread holds it.
  auto *poll = new StandingPoll{new_ProxyMutex()};
  thread->schedule_every(poll, -HRTIME_MSECONDS(1));
  // If a REQUIRE below fails, still take the poll off, so that cases run after this one see a thread without one.
  struct StopOnExit {
    StandingPoll *poll;
    ~StopOnExit()
    {
      if (poll != nullptr) {
        poll->stop.store(true);
      }
    }
  } stop_on_exit{poll};
  REQUIRE(poll->running.wait_until_set());

  int ran_after_poll = 0;
  for (int trial = 0; trial < FOLLOW_UP_TRIALS; ++trial) {
    // On the heap and freed only once the follow-up ran: if the wait fails they are leaked, not destroyed under events
    // the thread still holds.
    auto *follow_up = new FollowUp{new_ProxyMutex()};
    auto *timer     = new TimerSchedulingFollowUp{new_ProxyMutex(), *follow_up};
    thread->schedule_in(timer, HRTIME_MSECONDS(1));
    REQUIRE(follow_up->done.wait_until_set());
    // Neither a poll nor the poll event may come between the timer and its follow-up.
    if (follow_up->polls_at_run.load() != timer->polls_at_fire.load() ||
        follow_up->poll_runs_at_run.load() != timer->poll_runs_at_fire.load()) {
      ++ran_after_poll;
    }
    delete timer;
    delete follow_up;
  }

  // The other cases need a thread without poll events, so take this one off before checking.
  poll->stop.store(true);
  REQUIRE(poll->stopped.wait_until_set());
  stop_on_exit.poll = nullptr;
  delete poll;

  INFO(ran_after_poll << " of " << FOLLOW_UP_TRIALS << " follow-ups ran after the thread polled or its poll event ran");
  CHECK(ran_after_poll == 0);
}
