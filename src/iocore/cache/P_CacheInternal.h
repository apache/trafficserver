/** @file

  A brief file description

  @par License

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

#pragma once

#include "P_CacheHosting.h"
#include "iocore/eventsystem/Continuation.h"
#include "P_CacheHttp.h"
#include "tsutil/Metrics.h"

#include "CacheVC.h"
#include "CacheEvacuateDocVC.h"

struct EvacuationBlock;

// Compilation Options

#define ALTERNATES 1
// #define CACHE_LOCK_FAIL_RATE         0.001
// #define CACHE_AGG_FAIL_RATE          0.005
#define MAX_CACHE_VCS_PER_THREAD 500

#define INTEGRAL_FRAGS 4

#ifdef DEBUG
#define DDbg(dbg_ctl, fmt, ...) Dbg(dbg_ctl, fmt, ##__VA_ARGS__)
#else
#define DDbg(dbg_ctl, fmt, ...)
#endif

#define AIO_SOFT_FAILURE -100000

#ifndef CACHE_LOCK_FAIL_RATE
#define CACHE_TRY_LOCK(_l, _m, _t) MUTEX_TRY_LOCK(_l, _m, _t)
#else
#define CACHE_TRY_LOCK(_l, _m, _t)                                                    \
  MUTEX_TRY_LOCK(_l, _m, _t);                                                         \
  if ((uint32_t)_t->generator.random() < (uint32_t)(UINT_MAX * CACHE_LOCK_FAIL_RATE)) \
  CACHE_MUTEX_RELEASE(_l)
#endif

extern int cache_config_mutex_spin_time;

/** Try-lock for a stripe mutex.

  A NonOwningMutexTryLock, which skips the reference count increment and decrement MutexTryLock does on every try. On a
  hot stripe that count is the most contended cache line. A stripe and its mutex live until shutdown, so a raw pointer
  is safe here. The constructor takes the stripe, not a mutex, so the compiler keeps this lock to a stripe's own mutex;
  another mutex could be freed while the lock still pointed at it.

  If another thread holds the mutex, the constructor keeps trying for up to proxy.config.cache.mutex_spin_time. Stripe
  locks are mostly held for a few microseconds, while a caller that gives up waits for a timed event, which takes
  milliseconds. The limit keeps a long hold, such as a directory sync, from stalling the event loop.
 */
class StripeTryLock final : public NonOwningMutexTryLock
{
public:
  StripeTryLock(
#ifdef DEBUG
    const SourceLocation &location, const char *ahandler,
#endif
    StripeSM *s, EThread *t)
    : NonOwningMutexTryLock(
#ifdef DEBUG
        location, ahandler,
#endif
        s->mutex.get(), t)
  {
    if (!is_locked() && cache_config_mutex_spin_time > 0) {
      spin(
#ifdef DEBUG
        location, ahandler,
#endif
        t);
    }
  }

private:
  /// Keep trying for the mutex until it is locked or the configured spin time has passed.
  void spin(
#ifdef DEBUG
    const SourceLocation &location, const char *ahandler,
#endif
    EThread *t);
};

#ifdef DEBUG
#define STRIPE_MUTEX_TRY_LOCK(_l, _s, _t) StripeTryLock _l(MakeSourceLocation(), (char *)nullptr, _s, _t)
#else
#define STRIPE_MUTEX_TRY_LOCK(_l, _s, _t) StripeTryLock _l(_s, _t)
#endif

#ifndef CACHE_LOCK_FAIL_RATE
#define STRIPE_TRY_LOCK(_l, _s, _t) STRIPE_MUTEX_TRY_LOCK(_l, _s, _t)
#else
#define STRIPE_TRY_LOCK(_l, _s, _t)                                                   \
  STRIPE_MUTEX_TRY_LOCK(_l, _s, _t);                                                  \
  if ((uint32_t)_t->generator.random() < (uint32_t)(UINT_MAX * CACHE_LOCK_FAIL_RATE)) \
  MUTEX_RELEASE(_l)
#endif

#define VC_LOCK_RETRY_EVENT()                                                                                         \
  do {                                                                                                                \
    ts::Metrics::Counter::increment(cache_rsb.stripe_lock_contention);                                                \
    if (stripe && stripe->cache_vol) {                                                                                \
      ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.stripe_lock_contention);                             \
    }                                                                                                                 \
    trigger = mutex->thread_holding->schedule_in_local(this, HRTIME_MSECONDS(cache_config_mutex_retry_delay), event); \
    return EVENT_CONT;                                                                                                \
  } while (0)

#define VC_SCHED_LOCK_RETRY()                                                                                  \
  do {                                                                                                         \
    ts::Metrics::Counter::increment(cache_rsb.stripe_lock_contention);                                         \
    if (stripe && stripe->cache_vol) {                                                                         \
      ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.stripe_lock_contention);                      \
    }                                                                                                          \
    trigger = mutex->thread_holding->schedule_in_local(this, HRTIME_MSECONDS(cache_config_mutex_retry_delay)); \
    return EVENT_CONT;                                                                                         \
  } while (0)

// Variant for writer lock contention (write_vc->mutex during read aggregation)
#define VC_SCHED_WRITER_LOCK_RETRY()                                                                           \
  do {                                                                                                         \
    ts::Metrics::Counter::increment(cache_rsb.writer_lock_contention);                                         \
    trigger = mutex->thread_holding->schedule_in_local(this, HRTIME_MSECONDS(cache_config_mutex_retry_delay)); \
    return EVENT_CONT;                                                                                         \
  } while (0)

#define CONT_SCHED_LOCK_RETRY_RET(_c)                                                                  \
  do {                                                                                                 \
    _c->mutex->thread_holding->schedule_in_local(_c, HRTIME_MSECONDS(cache_config_mutex_retry_delay)); \
    return EVENT_CONT;                                                                                 \
  } while (0)

#define CONT_SCHED_LOCK_RETRY(_c) _c->mutex->thread_holding->schedule_in_local(_c, HRTIME_MSECONDS(cache_config_mutex_retry_delay))

#define VC_SCHED_WRITER_RETRY(_delay_ms)                          \
  do {                                                            \
    ink_assert(!trigger);                                         \
    writer_lock_retry++;                                          \
    ink_hrtime _t = HRTIME_MSECONDS(_delay_ms);                   \
    if (writer_lock_retry > 2)                                    \
      _t = HRTIME_MSECONDS(_delay_ms) * 2;                        \
    trigger = mutex->thread_holding->schedule_in_local(this, _t); \
    return EVENT_CONT;                                            \
  } while (0)

extern CacheStatsBlock cache_rsb;

// Global default volumes host record (initialized from proxy.config.cache.default_volumes)
extern CacheHostRecord *default_volumes_host_rec;

// Configuration
extern int cache_config_dir_sync_frequency;
extern int cache_config_dir_sync_delay;
extern int cache_config_dir_sync_max_write;
extern int cache_config_dir_sync_parallel_tasks;
extern int cache_config_http_max_alts;
extern int cache_config_log_alternate_eviction;
extern int cache_config_permit_pinning;
extern int cache_config_select_alternate;
extern int cache_config_max_doc_size;
extern int cache_config_min_average_object_size;
extern int cache_config_agg_write_backlog;
extern int cache_config_enable_checksum;
extern int cache_config_alt_rewrite_max_size;
extern int cache_config_read_while_writer;
extern int cache_config_agg_write_backlog;
extern int cache_config_ram_cache_compress;
extern int cache_config_ram_cache_compress_percent;
extern int cache_config_ram_cache_use_seen_filter;
extern int cache_config_ram_cache_s3fifo_main_percent;
extern int cache_config_ram_cache_s3fifo_ghost_size_percent;
extern int cache_config_ram_cache_s3fifo_ghost_mem_percent;
extern int cache_config_ram_cache_s3fifo_promote_threshold;
extern int cache_config_hit_evacuate_percent;
extern int cache_config_hit_evacuate_size_limit;
extern int cache_config_force_sector_size;
extern int cache_config_target_fragment_size;
extern int cache_config_mutex_retry_delay;
extern int cache_read_while_writer_retry_delay;
extern int cache_config_read_while_writer_max_retries;

#define PUSH_HANDLER(_x)                       \
  do {                                         \
    ink_assert(!handler.is<&CacheVC::dead>()); \
    save_handler = handler;                    \
    handler.set<_x>();                         \
  } while (0)

#define POP_HANDLER                            \
  do {                                         \
    handler = save_handler;                    \
    ink_assert(!handler.is<&CacheVC::dead>()); \
  } while (0)

/// Counts a try for the lock of @a stripe that another thread's hold defeated.
inline void
count_stripe_lock_contention(StripeSM const *stripe)
{
  ts::Metrics::Counter::increment(cache_rsb.stripe_lock_contention);
  if (stripe->cache_vol) {
    ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.stripe_lock_contention);
  }
}

struct CacheRemoveCont : public Continuation {
  int event_handler(int event, void *data);

  CacheRemoveCont() : Continuation(nullptr) {}
};

// Global Data
extern ClassAllocator<CacheVC, false>            cacheVConnectionAllocator;
extern ClassAllocator<CacheEvacuateDocVC, false> cacheEvacuateDocVConnectionAllocator;
// Function Prototypes
int                 cache_write(CacheVC *, CacheHTTPInfoVector *);
int                 get_alternate_index(CacheHTTPInfoVector *cache_vector, CacheKey key);
CacheEvacuateDocVC *new_DocEvacuator(int nbytes, StripeSM *stripe);

struct AIO_failure_handler : public Continuation {
  int handle_disk_failure(int event, void *data);

  AIO_failure_handler() : Continuation(new_ProxyMutex()) { SET_HANDLER(&AIO_failure_handler::handle_disk_failure); }
};

// inline Functions

inline CacheVC *
new_CacheVC(Continuation *cont)
{
  EThread *t          = cont->mutex->thread_holding;
  CacheVC *c          = THREAD_ALLOC(cacheVConnectionAllocator, t);
  c->vector.data.data = &c->vector.data.fast_data[0];
  c->_action          = cont;
  c->mutex            = cont->mutex;
  c->start_time       = ink_get_hrtime();
  c->setThreadAffinity(t);
  ink_assert(c->trigger == nullptr);
  static DbgCtl dbg_ctl{"cache_new"};
  Dbg(dbg_ctl, "new %p", c);
  dir_clear(&c->dir);
  return c;
}

inline int
free_CacheVCCommon(CacheVC *cont)
{
  static DbgCtl dbg_ctl{"cache_free"};
  Dbg(dbg_ctl, "free %p", cont);
  ProxyMutex *mutex  = cont->mutex.get();
  StripeSM   *stripe = cont->stripe;

  if (stripe) {
    ts::Metrics::Gauge::decrement(cache_rsb.status[cont->op_type].active);
    ts::Metrics::Gauge::decrement(stripe->cache_vol->vol_rsb.status[cont->op_type].active);
    if (cont->closed > 0) {
      ts::Metrics::Counter::increment(cache_rsb.status[cont->op_type].success);
      ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[cont->op_type].success);
    } // else abort,cancel
  }
  ink_assert(mutex->thread_holding == this_ethread());
  if (cont->trigger) {
    cont->trigger->cancel();
  }
  ink_assert(!cont->is_io_in_progress());
  ink_assert(!cont->od);
  cont->io.action = nullptr;
  cont->io.mutex.clear();
  cont->io.aio_result       = 0;
  cont->io.aiocb.aio_nbytes = 0;
  cont->request.reset();
  cont->vector.clear();
  cont->vio.buffer.clear();
  cont->vio.mutex.clear();
  if (cont->vio.op == VIO::WRITE && cont->alternate_index == CACHE_ALT_INDEX_DEFAULT) {
    cont->alternate.destroy();
  } else {
    cont->alternate.clear();
  }
  cont->_action.cancelled = 0;
  cont->_action.mutex.clear();
  cont->mutex.clear();
  cont->buf.clear();
  cont->first_buf.clear();
  cont->blocks.clear();
  cont->writer_buf.clear();
  cont->alternate_index = CACHE_ALT_INDEX_DEFAULT;

  ats_free(cont->scan_stripe_map);
  cont->scan_stripe_map = nullptr;

  // Region C is reset by the constructor when this CacheVC is allocated again.
#ifdef DEBUG
  SET_CONTINUATION_HANDLER(cont, &CacheVC::dead);
#endif
  return EVENT_DONE;
}

inline int
free_CacheVC(CacheVC *cont)
{
  free_CacheVCCommon(cont);
  THREAD_FREE(cont, cacheVConnectionAllocator, this_thread());
  return EVENT_DONE;
}

inline int
free_CacheEvacuateDocVC(CacheEvacuateDocVC *cont)
{
  free_CacheVCCommon(cont);
  THREAD_FREE(cont, cacheEvacuateDocVConnectionAllocator, this_thread());
  return EVENT_DONE;
}

inline int
CacheVC::calluser(int event)
{
  if (stripe) {
    Mutex_release_unadopted(stripe->mutex.get(), this_ethread());
  }
  recursive++;
  ink_assert(!stripe || this_ethread() != stripe->mutex->thread_holding);
  vio.cont->handleEvent(event, &vio);
  recursive--;
  if (closed) {
    die();
    return EVENT_DONE;
  }
  return EVENT_CONT;
}

inline int
CacheVC::callcont(int event)
{
  if (stripe) {
    Mutex_release_unadopted(stripe->mutex.get(), this_ethread());
  }
  recursive++;
  ink_assert(!stripe || this_ethread() != stripe->mutex->thread_holding);
  _action.continuation->handleEvent(event, this);
  recursive--;
  if (closed) {
    die();
  } else if (vio.vc_server) {
    handleEvent(EVENT_IMMEDIATE, nullptr);
  }
  return EVENT_DONE;
}

inline int
CacheVC::do_read_call(CacheKey *akey)
{
  doc_pos             = 0;
  read_key            = akey;
  io.aiocb.aio_nbytes = dir_approx_size(&dir);
  PUSH_HANDLER(&CacheVC::handleRead);
  return handleRead(EVENT_CALL, nullptr);
}

inline int
CacheVC::do_write_call()
{
  PUSH_HANDLER(&CacheVC::handleWrite);
  return handleWrite(EVENT_CALL, nullptr);
}

inline void
CacheVC::cancel_trigger()
{
  if (trigger) {
    trigger->cancel_action();
    trigger = nullptr;
  }
}

inline int
CacheVC::die()
{
  if (vio.op == VIO::WRITE) {
    if (f.update && total_len) {
      ink_assert(alternate.valid());
      alternate.object_key_set(earliest_key);
    }
    if (!is_io_in_progress()) {
      SET_HANDLER(&CacheVC::openWriteClose);
      if (!recursive) {
        openWriteClose(EVENT_NONE, nullptr);
      }
    } // else catch it at the end of openWriteWriteDone
    return EVENT_CONT;
  } else {
    if (is_io_in_progress()) {
      save_handler.set<&CacheVC::openReadClose>();
    } else {
      SET_HANDLER(&CacheVC::openReadClose);
      if (!recursive) {
        openReadClose(EVENT_NONE, nullptr);
      }
    }
    return EVENT_CONT;
  }
}

inline int
CacheVC::handleWriteLock(int /* event ATS_UNUSED */, Event *e)
{
  cancel_trigger();
  int ret = 0;
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      ts::Metrics::Counter::increment(cache_rsb.stripe_lock_contention);
      if (stripe->cache_vol) {
        ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.stripe_lock_contention);
      }
      set_agg_write_in_progress();
      trigger = mutex->thread_holding->schedule_in_local(this, HRTIME_MSECONDS(cache_config_mutex_retry_delay));
      return EVENT_CONT;
    }
    ret = handleWrite(EVENT_CALL, e);
  }
  if (ret == EVENT_RETURN) {
    return handleEvent(AIO_EVENT_DONE, nullptr);
  }
  return EVENT_CONT;
}

inline int
CacheVC::do_write_lock()
{
  PUSH_HANDLER(&CacheVC::handleWriteLock);
  return handleWriteLock(EVENT_NONE, nullptr);
}

inline int
CacheVC::do_write_lock_call()
{
  PUSH_HANDLER(&CacheVC::handleWriteLock);
  return handleWriteLock(EVENT_CALL, nullptr);
}

inline bool
CacheVC::writer_done()
{
  OpenDirEntry *cod = od;
  if (!cod) {
    cod = stripe->open_read(&first_key);
  }
  CacheVC *w = (cod) ? cod->writers.head : nullptr;
  // If the write vc started after the reader, then its not the
  // original writer, since we never choose a writer that started
  // after the reader. The original writer was deallocated and then
  // reallocated for the same first_key
  for (; w && (w != write_vc || w->start_time > start_time); w = w->opendir_link.next) {
    ;
  }
  if (!w) {
    return true;
  }
  return false;
}

void inline rand_CacheKey(CacheKey *next_key)
{
  EThread *ethread = this_ethread();
  next_key->b[0]   = ethread->generator.random();
  next_key->b[1]   = ethread->generator.random();
}

extern const uint8_t CacheKey_next_table[256];
void inline next_CacheKey(CacheKey *next, const CacheKey *key)
{
  next->u8[0] = CacheKey_next_table[key->u8[0]];
  for (int i = 1; i < 16; i++) {
    next->u8[i] = CacheKey_next_table[(next->u8[i - 1] + key->u8[i]) & 0xFF];
  }
}

extern const uint8_t CacheKey_prev_table[256];
void inline prev_CacheKey(CacheKey *prev, const CacheKey *key)
{
  for (int i = 15; i > 0; i--) {
    prev->u8[i] = 256 + CacheKey_prev_table[key->u8[i]] - key->u8[i - 1];
  }
  prev->u8[0] = CacheKey_prev_table[key->u8[0]];
}

inline unsigned int
next_rand(unsigned int *p)
{
  unsigned int seed = *p;
  seed              = 1103515145 * seed + 12345;
  *p                = seed;
  return seed;
}

extern ClassAllocator<CacheRemoveCont, false> cacheRemoveContAllocator;

inline CacheRemoveCont *
new_CacheRemoveCont()
{
  CacheRemoveCont *cache_rm = cacheRemoveContAllocator.alloc();

  cache_rm->mutex = new_ProxyMutex();
  SET_CONTINUATION_HANDLER(cache_rm, &CacheRemoveCont::event_handler);
  return cache_rm;
}

inline void
free_CacheRemoveCont(CacheRemoveCont *cache_rm)
{
  cache_rm->mutex = nullptr;
  cacheRemoveContAllocator.free(cache_rm);
}

inline int
CacheRemoveCont::event_handler(int /* event ATS_UNUSED */, void * /* data ATS_UNUSED */)
{
  free_CacheRemoveCont(this);
  return EVENT_DONE;
}

struct CacheHostRecord;
class StripeSM;
class CacheHostTable;

struct Cache {
  int            cache_read_done       = 0;
  int            total_good_nvol       = 0;
  int            total_nvol            = 0;
  CacheInitState ready                 = CacheInitState::INITIALIZING;
  int64_t        cache_size            = 0; // in store block size
  int            total_initialized_vol = 0;
  CacheType      scheme                = CacheType::NONE;

  mutable ReplaceablePtr<CacheHostTable> hosttable;

  int open(bool reconfigure, bool fix);
  int close();

  Action *lookup(Continuation *cont, const CacheKey *key, CacheFragType type, std::string_view hostname) const;
  Action *open_read(Continuation *cont, const CacheKey *key, CacheFragType type,
                    std::string_view hostname = std::string_view{}) const;
  Action *open_write(Continuation *cont, const CacheKey *key, CacheFragType frag_type, int options = 0, time_t pin_in_cache = 0,
                     std::string_view hostname = std::string_view{}) const;
  Action *remove(Continuation *cont, const CacheKey *key, CacheFragType type = CACHE_FRAG_TYPE_HTTP,
                 std::string_view hostname = std::string_view{}) const;
  Action *scan(Continuation *cont, std::string_view hostname = std::string_view{}, int KB_per_second = 2500) const;

  Action     *open_read(Continuation *cont, const CacheKey *key, CacheHTTPHdr *request, const HttpConfigAccessor *params,
                        CacheFragType type, std::string_view hostname = std::string_view{},
                        const CacheHostRecord *volume_host_rec = nullptr) const;
  Action     *open_write(Continuation *cont, const CacheKey *key, CacheHTTPInfo *old_info, time_t pin_in_cache = 0,
                         CacheFragType type = CACHE_FRAG_TYPE_HTTP, std::string_view hostname = std::string_view{},
                         const CacheHostRecord *volume_host_rec = nullptr) const;
  static void generate_key(CryptoHash *hash, CacheURL *url);
  static void generate_key(HttpCacheKey *hash, CacheURL *url, bool ignore_query = false, cache_generation_t generation = -1);

  // These generate functions are used for backward compatibility with caches created with ATS9.2
  // see `proxy.config.http.cache.try_compat_key_read`
  static void generate_key92(CryptoHash *hash, CacheURL *url);
  static void generate_key92(HttpCacheKey *hash, CacheURL *url, bool ignore_query = false, cache_generation_t generation = -1);

  void vol_initialized(bool result);

  int open_done();

  StripeSM *key_to_stripe(const CacheKey *key, std::string_view hostname, const CacheHostRecord *volume_host_rec = nullptr) const;

  Cache() {}
};

extern Cache *theCache;
extern Cache *caches[NUM_CACHE_FRAG_TYPES];

inline void
Cache::generate_key(CryptoHash *hash, CacheURL *url)
{
  url->hash_get(hash);
}

inline void
Cache::generate_key(HttpCacheKey *key, CacheURL *url, bool ignore_query, cache_generation_t generation)
{
  key->hostname = url->host_get();
  url->hash_get(&key->hash, ignore_query, generation);
}

inline void
Cache::generate_key92(CryptoHash *hash, CacheURL *url)
{
  url->hash_get92(hash);
}

inline void
Cache::generate_key92(HttpCacheKey *key, CacheURL *url, bool ignore_query, cache_generation_t generation)
{
  key->hostname = url->host_get();
  url->hash_get92(&key->hash, ignore_query, generation);
}

inline unsigned int
cache_hash(const CryptoHash &hash)
{
  uint64_t     f     = hash.fold();
  unsigned int mhash = static_cast<unsigned int>(f >> 32);
  return mhash;
}
