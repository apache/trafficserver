/** @file

  Unit tests for StripeTryLock and the STRIPE_MUTEX_TRY_LOCK and STRIPE_TRY_LOCK macros.

  StripeTryLock must behave as MutexTryLock does in every case. The one difference allowed is that it holds a raw
  ProxyMutex pointer, so it leaves the mutex's reference count alone where MutexTryLock holds a reference while it lives.
  It is built from a stripe, so every case locks the mutex of a real StripeSM.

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
#include "test_doubles.h"

#include "../P_CacheInternal.h"

#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <ostream>
#include <thread>
#include <type_traits>
#include <vector>

// Required by main.h
int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{
#ifdef DEBUG
#define LOCK_SITE MakeSourceLocation(), nullptr,
#else
#define LOCK_SITE
#endif

// The constructor takes a stripe, so a lock on any other mutex does not compile.
#ifdef DEBUG
static_assert(std::is_constructible_v<StripeTryLock, SourceLocation const &, char const *, StripeSM *, EThread *>);
static_assert(!std::is_constructible_v<StripeTryLock, SourceLocation const &, char const *, ProxyMutex *, EThread *>);
static_assert(!std::is_constructible_v<StripeTryLock, SourceLocation const &, char const *, Ptr<ProxyMutex> &, EThread *>);
#else
static_assert(std::is_constructible_v<StripeTryLock, StripeSM *, EThread *>);
static_assert(!std::is_constructible_v<StripeTryLock, ProxyMutex *, EThread *>);
static_assert(!std::is_constructible_v<StripeTryLock, Ptr<ProxyMutex> &, EThread *>);
#endif

/** A StripeSM of the case's own, outside the cache, so no cache thread contends for its mutex. */
struct TestStripe {
  CacheDisk disk;
  StripeSM  sm{prepared(disk), 10, 0};

  static CacheDisk *
  prepared(CacheDisk &d)
  {
    init_disk(d);
    return &d;
  }

  StripeSM *
  get()
  {
    return &sm;
  }

  ProxyMutex *
  mutex() const
  {
    return sm.mutex.get();
  }
};

/** Runs f on a new thread under an EThread of its own, and waits for it. */
template <typename F>
void
on_other_thread(F &&f)
{
  std::thread th([&f] {
    EThread *self = new EThread();
    self->set_specific();
    f(self);
    delete self;
  });
  th.join();
}

/** Whether another thread can take the mutex now. The probe gives the mutex back before it returns. */
bool
lockable_elsewhere(ProxyMutex *m)
{
  bool locked = false;
  on_other_thread([&](EThread *self) {
    locked = MUTEX_TAKE_TRY_LOCK(m, self);
    if (locked) {
      Mutex_unlock(m, self);
    }
  });
  return locked;
}

/** Holds a mutex from another thread, under an EThread of its own, until release(). */
class Holder
{
public:
  explicit Holder(ProxyMutex *m) : _m(m)
  {
    _thread = std::thread([this] {
      EThread *self = new EThread();
      self->set_specific();
      bool locked = false;
      for (int i = 0; i < 1000 && !locked; ++i) {
        locked = MUTEX_TAKE_TRY_LOCK(_m, self);
        if (!locked) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      {
        std::unique_lock<std::mutex> lk(_lock);
        _self  = self;
        _held  = locked;
        _ready = true;
        _cv.notify_all();
        _cv.wait(lk, [this] { return _release; });
      }
      if (locked) {
        Mutex_unlock(_m, self);
      }
      delete self;
    });
    std::unique_lock<std::mutex> lk(_lock);
    _cv.wait(lk, [this] { return _ready; });
  }

  ~Holder() { release(); }

  bool
  held() const
  {
    return _held;
  }

  EThread *
  thread() const
  {
    return _self;
  }

  void
  release()
  {
    if (_thread.joinable()) {
      {
        std::lock_guard<std::mutex> lk(_lock);
        _release = true;
      }
      _cv.notify_all();
      _thread.join();
    }
  }

private:
  ProxyMutex             *_m;
  std::thread             _thread;
  std::mutex              _lock;
  std::condition_variable _cv;
  EThread                *_self    = nullptr;
  bool                    _ready   = false;
  bool                    _held    = false;
  bool                    _release = false;
};

/** What a caller can observe of a lock object and its mutex. */
struct State {
  enum Who { NONE, THIS_THREAD, OTHER_THREAD };

  bool locked   = false; ///< is_locked()
  bool mutex_ok = false; ///< get_mutex() is the mutex it was given
  Who  holder   = NONE;  ///< which thread thread_holding names
  int  nested   = 0;     ///< nthread_holding
  bool adopt    = false; ///< adopt_pending
  bool free     = false; ///< another thread can take the mutex

  bool
  operator==(State const &that) const
  {
    return locked == that.locked && mutex_ok == that.mutex_ok && holder == that.holder && nested == that.nested &&
           adopt == that.adopt && free == that.free;
  }
};

std::ostream &
operator<<(std::ostream &os, State const &s)
{
  return os << "{locked " << s.locked << ", mutex_ok " << s.mutex_ok << ", holder " << s.holder << ", nested " << s.nested
            << ", adopt " << s.adopt << ", free " << s.free << "}";
}

/** The mutex's state, with no lock object. Reads the holding fields before the probe, which may take the mutex. */
State
mutex_state(ProxyMutex *m)
{
  EThread *const holder = m->thread_holding;

  State s;
  s.holder = holder == nullptr ? State::NONE : holder == this_ethread() ? State::THIS_THREAD : State::OTHER_THREAD;
  s.nested = m->nthread_holding;
  s.adopt  = m->adopt_pending;
  s.free   = lockable_elsewhere(m);
  return s;
}

template <typename Lock>
State
state(Lock const &lock, ProxyMutex *m)
{
  State s    = mutex_state(m);
  s.locked   = lock.is_locked();
  s.mutex_ok = lock.get_mutex() == m;
  return s;
}

/** Builds either lock type in place, since neither can be moved or copied. */
struct UseMutexTryLock {
  using Lock = MutexTryLock;
  static void
  make(std::optional<Lock> &lock, TestStripe &s, EThread *t)
  {
    lock.emplace(LOCK_SITE s.sm.mutex, t);
  }
};

struct UseStripeTryLock {
  using Lock = StripeTryLock;
  static void
  make(std::optional<Lock> &lock, TestStripe &s, EThread *t)
  {
    lock.emplace(LOCK_SITE s.get(), t);
  }
};

/** One sequence covering every call, recording what a caller can observe after each step. Refcounts are left out: they
    are where the two types differ by design, and the refcount case covers them. */
template <typename Use>
std::vector<State>
trace()
{
  using Lock           = typename Use::Lock;
  EThread           *t = this_ethread();
  TestStripe         stripe;
  ProxyMutex *const  raw = stripe.mutex();
  std::vector<State> out;

  auto ret = [&](bool r) {
    State s;
    s.locked = r;
    out.push_back(s);
  };

  std::optional<Lock> outer, inner, next;

  // Lock, nest, refuse a nested hand_off, hand off the outer hold, adopt it, release twice.
  Use::make(outer, stripe, t);
  out.push_back(state(*outer, raw));
  Use::make(inner, stripe, t);
  out.push_back(state(*inner, raw));
  ret(inner->hand_off());
  out.push_back(state(*inner, raw));
  inner.reset();
  out.push_back(mutex_state(raw));
  ret(outer->hand_off());
  out.push_back(state(*outer, raw));
  ret(outer->hand_off());
  outer.reset();
  out.push_back(mutex_state(raw));
  Use::make(next, stripe, t);
  out.push_back(state(*next, raw));
  next->release();
  out.push_back(state(*next, raw));
  next->release();
  out.push_back(state(*next, raw));
  next.reset();
  out.push_back(mutex_state(raw));

  // A hold handed off that no lock adopts, given back by Mutex_release_unadopted.
  Use::make(outer, stripe, t);
  ret(outer->hand_off());
  outer.reset();
  out.push_back(mutex_state(raw));
  Mutex_release_unadopted(raw, t);
  out.push_back(mutex_state(raw));

  // Release inside a hold taken by other code: neither release nor the destructor may touch that hold.
  MUTEX_TAKE_LOCK(raw, t);
  Use::make(inner, stripe, t);
  out.push_back(state(*inner, raw));
  inner->release();
  out.push_back(state(*inner, raw));
  inner.reset();
  out.push_back(mutex_state(raw));
  MUTEX_UNTAKE_LOCK(raw, t);
  out.push_back(mutex_state(raw));

  // Another thread holds the mutex.
  {
    Holder holder(raw);
    REQUIRE(holder.held());
    Use::make(outer, stripe, t);
    out.push_back(state(*outer, raw));
    ret(outer->hand_off());
    out.push_back(state(*outer, raw));
    outer->release();
    outer.reset();
    out.push_back(mutex_state(raw));
    holder.release();
  }
  out.push_back(mutex_state(raw));

  // After the holder lets go, a lock from this thread succeeds.
  Use::make(outer, stripe, t);
  out.push_back(state(*outer, raw));
  outer.reset();
  out.push_back(mutex_state(raw));
  return out;
}

} // namespace

TEST_CASE("StripeTryLock lock and unlock")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();
  {
    StripeTryLock lock(LOCK_SITE stripe.get(), t);
    CHECK(lock.is_locked());
    CHECK(lock.get_mutex() == m);
    CHECK(m->thread_holding == t);
    CHECK(m->nthread_holding == 1);
    CHECK(!m->adopt_pending);
    CHECK(!lockable_elsewhere(m));
  }
  CHECK(m->thread_holding == nullptr);
  CHECK(m->nthread_holding == 0);
  CHECK(lockable_elsewhere(m));
}

TEST_CASE("StripeTryLock nested hold")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();
  {
    StripeTryLock outer(LOCK_SITE stripe.get(), t);
    REQUIRE(outer.is_locked());
    {
      StripeTryLock inner(LOCK_SITE stripe.get(), t);
      CHECK(inner.is_locked());
      CHECK(m->nthread_holding == 2);
      CHECK(m->thread_holding == t);
    }
    // The inner hold ends; the outer one still holds the mutex.
    CHECK(outer.is_locked());
    CHECK(m->nthread_holding == 1);
    CHECK(m->thread_holding == t);
    CHECK(!lockable_elsewhere(m));
  }
  CHECK(m->nthread_holding == 0);
  CHECK(m->thread_holding == nullptr);
  CHECK(lockable_elsewhere(m));
}

TEST_CASE("StripeTryLock release")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();

  SECTION("release unlocks, and a second release and the destructor do nothing")
  {
    // An outer hold taken by other code shows any extra unlock: it would drop that hold too.
    MUTEX_TAKE_LOCK(m, t);
    {
      StripeTryLock lock(LOCK_SITE stripe.get(), t);
      REQUIRE(lock.is_locked());
      REQUIRE(m->nthread_holding == 2);
      lock.release();
      CHECK(!lock.is_locked());
      CHECK(lock.get_mutex() == m);
      CHECK(m->nthread_holding == 1);
      lock.release();
      CHECK(!lock.is_locked());
      CHECK(m->nthread_holding == 1);
    }
    CHECK(m->nthread_holding == 1);
    CHECK(m->thread_holding == t);
    MUTEX_UNTAKE_LOCK(m, t);
    CHECK(m->nthread_holding == 0);
    CHECK(lockable_elsewhere(m));
  }

  SECTION("release of the only hold frees the mutex")
  {
    StripeTryLock lock(LOCK_SITE stripe.get(), t);
    REQUIRE(lock.is_locked());
    lock.release();
    CHECK(!lock.is_locked());
    CHECK(m->nthread_holding == 0);
    CHECK(m->thread_holding == nullptr);
    CHECK(lockable_elsewhere(m));
  }
}

TEST_CASE("StripeTryLock hand_off")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();

  SECTION("an outermost hold is handed off and the next lock on this thread adopts it")
  {
    {
      StripeTryLock lock(LOCK_SITE stripe.get(), t);
      REQUIRE(lock.is_locked());
      CHECK(lock.hand_off());
      CHECK(!lock.is_locked());
      CHECK(m->adopt_pending);
      CHECK(m->nthread_holding == 1);
      CHECK(m->thread_holding == t);
      // A second hand_off has no hold to hand off.
      CHECK(!lock.hand_off());
      CHECK(m->adopt_pending);
      CHECK(m->nthread_holding == 1);
    }
    // The destructor leaves the handed off hold alone.
    CHECK(m->thread_holding == t);
    CHECK(m->nthread_holding == 1);
    CHECK(m->adopt_pending);
    CHECK(!lockable_elsewhere(m));
    {
      StripeTryLock next(LOCK_SITE stripe.get(), t);
      CHECK(next.is_locked());
      // Adopted, not nested.
      CHECK(m->nthread_holding == 1);
      CHECK(!m->adopt_pending);
      CHECK(m->thread_holding == t);
    }
    CHECK(m->nthread_holding == 0);
    CHECK(m->thread_holding == nullptr);
    CHECK(lockable_elsewhere(m));
  }

  SECTION("a nested hold is not handed off; it is released")
  {
    StripeTryLock outer(LOCK_SITE stripe.get(), t);
    REQUIRE(outer.is_locked());
    {
      StripeTryLock inner(LOCK_SITE stripe.get(), t);
      REQUIRE(inner.is_locked());
      REQUIRE(m->nthread_holding == 2);
      CHECK(!inner.hand_off());
      CHECK(!inner.is_locked());
      CHECK(!m->adopt_pending);
      CHECK(m->nthread_holding == 1);
    }
    CHECK(m->nthread_holding == 1);
    CHECK(!m->adopt_pending);
    CHECK(outer.is_locked());
    outer.release();
    CHECK(m->nthread_holding == 0);
    CHECK(lockable_elsewhere(m));
  }

  SECTION("a hold handed off that no lock adopts is given back by Mutex_release_unadopted")
  {
    {
      StripeTryLock lock(LOCK_SITE stripe.get(), t);
      REQUIRE(lock.is_locked());
      REQUIRE(lock.hand_off());
    }
    REQUIRE(m->nthread_holding == 1);
    Mutex_release_unadopted(m, t);
    CHECK(!m->adopt_pending);
    CHECK(m->nthread_holding == 0);
    CHECK(m->thread_holding == nullptr);
    CHECK(lockable_elsewhere(m));
  }
}

TEST_CASE("StripeTryLock refcount unchanged")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();
  // The stripe holds the mutex itself, and so does its open directory.
  int const base = m->refcount();
  REQUIRE(base >= 1);

  {
    StripeTryLock lock(LOCK_SITE stripe.get(), t);
    REQUIRE(lock.is_locked());
    CHECK(m->refcount() == base);
    {
      StripeTryLock inner(LOCK_SITE stripe.get(), t);
      CHECK(m->refcount() == base);
    }
    CHECK(lock.hand_off());
    CHECK(m->refcount() == base);
  }
  CHECK(m->refcount() == base);
  Mutex_release_unadopted(m, t);

  // Through the macro, as the cache uses it.
  {
    STRIPE_MUTEX_TRY_LOCK(lock, stripe.get(), t);
    CHECK(lock.is_locked());
    CHECK(lock.get_mutex() == m);
    CHECK(m->refcount() == base);
  }
  CHECK(m->refcount() == base);

  // A failed try leaves the count alone too.
  {
    Holder holder(m);
    REQUIRE(holder.held());
    {
      StripeTryLock lock(LOCK_SITE stripe.get(), t);
      CHECK(!lock.is_locked());
      CHECK(m->refcount() == base);
    }
    CHECK(m->refcount() == base);
  }

  // The difference StripeTryLock exists for: MutexTryLock holds a reference while it lives.
  {
    MUTEX_TRY_LOCK(lock, stripe.sm.mutex, t);
    REQUIRE(lock.is_locked());
    CHECK(m->refcount() == base + 1);
  }
  CHECK(m->refcount() == base);
}

TEST_CASE("StripeTryLock contention")
{
  EThread    *t = this_ethread();
  TestStripe  stripe;
  ProxyMutex *m = stripe.mutex();
  {
    Holder holder(m);
    REQUIRE(holder.held());
    REQUIRE(holder.thread() != t);
    {
      StripeTryLock lock(LOCK_SITE stripe.get(), t);
      CHECK(!lock.is_locked());
      CHECK(lock.get_mutex() == m);
      // The failed try leaves the holder's state as it was.
      CHECK(m->thread_holding == holder.thread());
      CHECK(m->nthread_holding == 1);
      CHECK(!m->adopt_pending);
      CHECK(!lock.hand_off());
      CHECK(!m->adopt_pending);
      lock.release();
      CHECK(!lock.is_locked());
      CHECK(m->thread_holding == holder.thread());
      CHECK(m->nthread_holding == 1);
    }
    // Neither did the destructor touch it.
    CHECK(m->thread_holding == holder.thread());
    CHECK(m->nthread_holding == 1);
    CHECK(!m->adopt_pending);

    // A failed try through the macro behaves the same.
    {
      STRIPE_MUTEX_TRY_LOCK(lock, stripe.get(), t);
      CHECK(!lock.is_locked());
    }
    CHECK(m->thread_holding == holder.thread());
    CHECK(m->nthread_holding == 1);
  }
  // Once the holder lets go, the mutex is free and this thread can take it.
  CHECK(m->thread_holding == nullptr);
  CHECK(m->nthread_holding == 0);
  {
    StripeTryLock lock(LOCK_SITE stripe.get(), t);
    CHECK(lock.is_locked());
    CHECK(m->nthread_holding == 1);
  }
  CHECK(lockable_elsewhere(m));
}

namespace
{
constexpr bool GETS_LOCK   = true;  ///< The try ends with the lock held.
constexpr bool MISSES_LOCK = false; ///< The try gives up.

constexpr std::chrono::milliseconds HOLD_TIME{100}; ///< How long a holder that lets go keeps the mutex.

struct SpinCase {
  char const *description;   ///< What the case exercises.
  int         spin_us;       ///< The value of proxy.config.cache.mutex_spin_time.
  bool        holder_leaves; ///< Whether the holder lets go HOLD_TIME after the try starts, or outlasts it.
  bool        is_locked;     ///< Whether the try ends with the lock held.
};

/** Sets the spin time for a scope. */
class SpinTime
{
public:
  explicit SpinTime(int us) : _saved(cache_config_mutex_spin_time) { cache_config_mutex_spin_time = us; }
  ~SpinTime() { cache_config_mutex_spin_time = _saved; }

private:
  int _saved;
};
} // namespace

TEST_CASE("StripeTryLock spins for a busy stripe")
{
  auto const test = GENERATE(values<SpinCase>({
    {"off, the holder lets go later",      0,        true,  MISSES_LOCK},
    {"the holder outlasts the spin",       2000,     false, MISSES_LOCK},
    {"the holder lets go during the spin", 30000000, true,  GETS_LOCK  },
  }));
  CAPTURE(test.description, test.spin_us, test.holder_leaves);

  EThread       *t = this_ethread();
  TestStripe     stripe;
  ProxyMutex    *m = stripe.mutex();
  SpinTime const spin_time(test.spin_us);
  Holder         holder(m);
  REQUIRE(holder.held());

  std::thread leave;
  if (test.holder_leaves) {
    leave = std::thread([&holder] {
      std::this_thread::sleep_for(HOLD_TIME);
      holder.release();
    });
  }

  auto const start = std::chrono::steady_clock::now();
  {
    StripeTryLock lock(LOCK_SITE stripe.get(), t);
    auto const    waited = std::chrono::steady_clock::now() - start;

    CHECK(lock.is_locked() == test.is_locked);
    if (test.is_locked) {
      CHECK(m->thread_holding == t);
      CHECK(m->nthread_holding == 1);
      CHECK(waited < std::chrono::microseconds(test.spin_us));
    } else {
      CHECK(waited >= std::chrono::microseconds(test.spin_us));
    }
  }
  if (leave.joinable()) {
    leave.join();
  }
  holder.release();
  CHECK(m->nthread_holding == 0);
  CHECK(lockable_elsewhere(m));
}

TEST_CASE("StripeTryLock parity with MutexTryLock")
{
  std::vector<State> const expect = trace<UseMutexTryLock>();
  std::vector<State> const got    = trace<UseStripeTryLock>();
  REQUIRE(expect.size() == got.size());
  for (std::size_t i = 0; i < expect.size(); ++i) {
    INFO("step " << i);
    CHECK(got[i] == expect[i]);
  }
}

namespace
{
/** Runs STRIPE_TRY_LOCK on a real stripe once the cache is up, then stops the event loop. */
class StripeTryLockStripeTest : public CacheInit
{
public:
  int
  cache_init_success_callback(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */) override
  {
    REQUIRE(CacheProcessor::IsCacheEnabled() == CacheInitState::INITIALIZED);
    REQUIRE(gnstripes >= 1);
    StripeSM *stripe = gstripes[0];
    EThread  *t      = this_ethread();
    int const base   = stripe->mutex->refcount();

    {
      // Cache threads take the stripe lock too, so retry a busy stripe.
      bool locked = false;
      for (int i = 0; i < 1000 && !locked; ++i) {
        STRIPE_TRY_LOCK(lock, stripe, t);
        locked = lock.is_locked();
        if (locked) {
          CHECK(lock.get_mutex() == stripe->mutex.get());
          CHECK(stripe->mutex->thread_holding == t);
          CHECK(stripe->mutex->nthread_holding == 1);
          CHECK(stripe->mutex->refcount() == base);
        } else {
          CHECK(stripe->mutex->refcount() == base);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      CHECK(locked);
    }
    CHECK(stripe->mutex->thread_holding != t);
    CHECK(stripe->mutex->refcount() == base);

    {
      Holder holder(stripe->mutex.get());
      REQUIRE(holder.held());
      {
        STRIPE_TRY_LOCK(lock, stripe, t);
        CHECK(!lock.is_locked());
        CHECK(stripe->mutex->refcount() == base);
      }
      CHECK(stripe->mutex->thread_holding == holder.thread());
      CHECK(stripe->mutex->nthread_holding == 1);
    }
    CHECK(stripe->mutex->refcount() == base);

    test_done();
    delete this;
    return EVENT_DONE;
  }
};
} // namespace

// Last, because it starts the cache and runs the event loop until the test stops it.
TEST_CASE("STRIPE_TRY_LOCK on a real stripe")
{
  init_cache(0);

  StripeTryLockStripeTest *init = new StripeTryLockStripeTest;

  this_ethread()->schedule_imm(init);
  this_thread()->execute();
}
