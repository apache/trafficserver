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

#include "P_CacheDoc.h"
#include "P_CacheHttp.h"
#include "P_CacheInternal.h"
#include "CacheVC.h"
#include "iocore/cache/HttpTransactCache.h"
#include "tscore/InkErrno.h"
#include "ts/ats_probe.h"

#include <cstdlib>

#ifdef DEBUG
#include "iocore/eventsystem/EThread.h"
#endif

namespace
{

DbgCtl dbg_ctl_cache_read{"cache_read"};
DbgCtl dbg_ctl_cache_seek{"cache_seek"};

#ifdef DEBUG

DbgCtl dbg_ctl_cache_read_agg{"cache_read_agg"};
DbgCtl dbg_ctl_cache_hit_evac{"cache_hit_evac"};

#endif

constexpr int MAX_READ_RECURSION_DEPTH = 10;

bool
is_read_while_writer_enabled(const HttpConfigAccessor *params)
{
  if (params != nullptr) {
    return params->get_read_while_writer() != 0;
  }
  return cache_config_read_while_writer != 0;
}

int
read_while_writer_max_retries(const HttpConfigAccessor *params)
{
  if (params != nullptr) {
    return params->get_read_while_writer_max_retries();
  }
  return cache_config_read_while_writer_max_retries;
}

int
read_while_writer_retry_delay(const HttpConfigAccessor *params)
{
  if (params != nullptr) {
    return params->get_read_while_writer_retry_delay();
  }
  return cache_read_while_writer_retry_delay;
}

// Per-thread recursion counter for openReadStartEarliest. The counter must
// outlive the CacheVC because the recursive handleEvent below can free `this`,
// after which any access through a CacheVC member would be a use-after-free.
thread_local int t_read_recursive = 0;

// Test hook: when the env variable ATS_TEST_FORCE_CORRUPT_DOC is set at startup
// every doc read is treated as having a bad magic, which drives
// openReadStartEarliest into the recursive Lread path. When an inner recursion
// level falls into free_CacheVC the outer frame then touches the recursion
// counter through the freed `this`; reaching the depth limit is not required to
// trigger it. Used by the Uranium test reproducer to observe the recursive-read
// use-after-free (ASan build) on the unfixed sources.
#if TS_HAS_TESTS
static bool const test_force_corrupt_doc = std::getenv("ATS_TEST_FORCE_CORRUPT_DOC") != nullptr;
#else
static constexpr bool test_force_corrupt_doc = false;
#endif

} // end anonymous namespace

uint32_t
CacheVC::load_http_info(CacheHTTPInfoVector *info, Doc *doc, RefCountObj *block_ptr)
{
  // The well-known string indexes, presence bits and slot accelerators these headers carry were
  // rebuilt by HTTPInfo::unmarshal(), which every marshalled object passes through exactly once.
  // This used to be done here instead, gated on the object being older than the running cache
  // version and on the fragment not coming from the RAM cache. Both gates were wrong: an object
  // written by a same-version build with a different well-known string table needs the same fixup,
  // and with proxy.config.cache.ram_cache.compress enabled the RAM cache holds the object still
  // marshalled, so a hit on it reaches here unfixed.
  return info->get_handles(doc->hdr(), doc->hlen, block_ptr);
}

int
CacheVC::openReadFromWriterFailure(int event, Event *e)
{
  od = nullptr;
  vector.clear(false);
  ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  ts::Metrics::Counter::increment(cache_rsb.read_busy_failure);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_busy_failure);
  _action.call_back(event, e);
  free_CacheVC(this);
  return EVENT_DONE;
}

/** The alternates a reader can choose from while an object is being written, and the writer of each.

    The alternates are copies, so a reader can select from them without the stripe lock and the writers' locks, which keep
    the originals alive.
 */
struct WriterCandidates {
  CacheHTTPInfoVector    alternates;
  std::vector<CacheVC *> writers; ///< The writer of each alternate, or nullptr if it is already in the cache. Not to be
                                  ///< dereferenced until writer_done() has found it still writing.

  void
  add(CacheHTTPInfo *info, CacheVC *writer)
  {
    CacheHTTPInfo copy;
    copy.copy(info);
    alternates.insert(&copy);
    writers.push_back(writer);
  }
};

namespace
{
/// The writer openReadChooseWriter() left the choice of to openReadSelectWriter().
constexpr int EVENT_SELECT_WRITER = EVENT_RESTART_DELAYED + 1;

/// The writer, no newer than a reader that started at @a start_time, of the alternate @a info, or nullptr.
CacheVC *
find_writer(OpenDirEntry *od, CacheHTTPInfo *info, ink_hrtime start_time)
{
  for (CacheVC *w = od->writers.head; w; w = w->opendir_link.next) {
    if (w->start_time <= start_time && info->m_alt == w->alternate.m_alt) {
      return w;
    }
  }
  return nullptr;
}

// Holds the mutex of each writer whose state a reader examines. A writer changes that state under its own mutex only.
class WriterLocks
{
public:
  explicit WriterLocks(EThread *thread) : _thread(thread) {}
  ~WriterLocks()
  {
    for (auto &m : _held) {
      MUTEX_UNTAKE_LOCK(m, _thread);
    }
  }
  WriterLocks(WriterLocks const &)            = delete;
  WriterLocks &operator=(WriterLocks const &) = delete;

  bool
  try_lock(CacheVC *writer)
  {
    if (!MUTEX_TAKE_TRY_LOCK(writer->mutex, _thread)) {
      return false;
    }
    _held.push_back(writer->mutex);
    return true;
  }

private:
  EThread                     *_thread;
  std::vector<Ptr<ProxyMutex>> _held;
};
} // namespace

int
CacheVC::openReadChooseWriter(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */, WriterCandidates &candidates)
{
  intptr_t    err = ECACHE_DOC_BUSY;
  CacheVC    *w   = nullptr;
  WriterLocks writer_locks(mutex->thread_holding);

  ink_assert(stripe->mutex->thread_holding == mutex->thread_holding && write_vc == nullptr);

  if (!od) {
    return EVENT_RETURN;
  }

  if (frag_type != CACHE_FRAG_TYPE_HTTP) {
    ink_assert(od->num_writers == 1);
    w = od->writers.head;
    if (w->start_time > start_time) {
      od = nullptr;
      return EVENT_RETURN;
    }
    if (!writer_locks.try_lock(w)) {
      od = nullptr;
      return EVENT_RESTART;
    }
    if (w->closed < 0) {
      od = nullptr;
      return EVENT_RETURN;
    }
    if (!w->closed) {
      return -err;
    }
    write_vc = w;
  } else {
    write_vector      = &od->vector;
    int write_vec_cnt = write_vector->count();
    for (int c = 0; c < write_vec_cnt; c++) {
      vector.insert(write_vector->get(c));
    }
    // check if all the writers who came before this reader have
    // set the http_info.
    for (w = static_cast<CacheVC *>(od->writers.head); w; w = static_cast<CacheVC *>(w->opendir_link.next)) {
      if (w->start_time > start_time) {
        continue;
      }
      if (!writer_locks.try_lock(w)) {
        od = nullptr;
        vector.clear(false);
        return EVENT_RESTART;
      }
      if (w->closed < 0) {
        continue;
      }
      if (!w->closed && !is_read_while_writer_enabled(params)) {
        return -err;
      }
      if (w->alternate_index != CACHE_ALT_INDEX_DEFAULT) {
        continue;
      }

      if (!w->closed && !w->alternate.valid()) {
        od = nullptr;
        ink_assert(!write_vc);
        vector.clear(false);
        return EVENT_CONT;
      }
      // construct the vector from the writers.
      int alt_ndx = CACHE_ALT_INDEX_DEFAULT;
      if (w->f.update) {
        // all Update cases. Need to get the alternate index.
        alt_ndx = get_alternate_index(&vector, w->update_key);
        // if its an alternate delete
        if (!w->alternate.valid()) {
          if (alt_ndx >= 0) {
            vector.remove(alt_ndx, false);
          }
          continue;
        }
      }
      if (w->alternate.valid()) {
        vector.insert(&w->alternate, alt_ndx);
      }
    }

    if (!vector.count()) {
      if (od->reading_vec) {
        // the writer(s) are reading the vector, so there is probably
        // an old vector. Since this reader came before any of the
        // current writers, we should return the old data
        od = nullptr;
        return EVENT_RETURN;
      }
      return -ECACHE_NO_DOC;
    }
    if (cache_config_select_alternate) {
      // A plugin must not run under the stripe lock. Copying the alternates is only worth it when there is one to run.
      if (HttpTransactCache::has_select_alt_hook()) {
        for (int i = 0; i < vector.count(); ++i) {
          candidates.add(vector.get(i), find_writer(od, vector.get(i), start_time));
        }
        vector.clear(false);
        od = nullptr;
        return EVENT_SELECT_WRITER;
      }
      alternate_index = HttpTransactCache::SelectFromAlternates(&vector, &request, params);
      if (alternate_index < 0) {
        return -ECACHE_ALT_MISS;
      }
    } else {
      alternate_index = 0;
    }
    write_vc = find_writer(od, vector.get(alternate_index), start_time);
    vector.clear(false);
    if (!write_vc) {
      DDbg(dbg_ctl_cache_read_agg, "%p: key: %X writer alternate different: %d", this, first_key.slice32(1), alternate_index);
      od = nullptr;
      return EVENT_RETURN;
    }

    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X eKey: %d # alts: %d, ndx: %d, # writers: %d writer: %p", this, first_key.slice32(1),
         write_vc->earliest_key.slice32(1), vector.count(), alternate_index, od->num_writers, write_vc);
  }
  return EVENT_NONE;
}

/** Select from the alternates openReadChooseWriter() collected, once the stripe lock is released.

    The writer chosen may finish while this runs, so openReadFromWriter() starts over with write_vc set, as it does after a
    retry, and checks that the writer is still there.
 */
int
CacheVC::openReadSelectWriter(WriterCandidates &candidates)
{
  ink_assert(stripe->mutex->thread_holding != this_ethread());

  alternate_index = HttpTransactCache::SelectFromAlternates(&candidates.alternates, &request, params);
  if (alternate_index < 0) {
    SET_HANDLER(&CacheVC::openReadFromWriterFailure);
    return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(-ECACHE_ALT_MISS));
  }
  write_vc = candidates.writers[alternate_index];
  if (!write_vc) {
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X writer alternate different: %d", this, first_key.slice32(1), alternate_index);
    SET_HANDLER(&CacheVC::openReadStartHead);
    return openReadStartHead(EVENT_IMMEDIATE, nullptr);
  }
  return openReadFromWriter(EVENT_IMMEDIATE, nullptr);
}

int
CacheVC::openReadFromWriter(int event, Event *e)
{
  if (!f.read_from_writer_called) {
    // The assignment to last_collision as nullptr was
    // made conditional after INKqa08411
    last_collision = nullptr;
    // Let's restart the clock from here - the first time this a reader
    // gets in this state. Its possible that the open_read was called
    // before the open_write, but the reader could not get the volume
    // lock. If we don't reset the clock here, we won't choose any writer
    // and hence fail the read request.
    start_time                = ink_get_hrtime();
    f.read_from_writer_called = 1;
  }
  cancel_trigger();
  intptr_t err = ECACHE_DOC_BUSY;
  DDbg(dbg_ctl_cache_read_agg, "%p: key: %X In openReadFromWriter", this, first_key.slice32(1));
  if (_action.cancelled) {
    od = nullptr; // only open for read so no need to close
    return free_CacheVC(this);
  }
  STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
  if (!lock.is_locked()) {
    VC_SCHED_LOCK_RETRY();
  }
  od = stripe->open_read(&first_key); // recheck in case the lock failed
  if (!od) {
    MUTEX_RELEASE(lock);
    write_vc = nullptr;
    SET_HANDLER(&CacheVC::openReadStartHead);
    return openReadStartHead(event, e);
  } else {
    ink_assert(od == stripe->open_read(&first_key));
  }
  if (!write_vc) {
    WriterCandidates candidates;
    int              ret = openReadChooseWriter(event, e, candidates);
    if (ret == EVENT_SELECT_WRITER) {
      MUTEX_RELEASE(lock);
      return openReadSelectWriter(candidates);
    } else if (ret < 0) {
      MUTEX_RELEASE(lock);
      SET_HANDLER(&CacheVC::openReadFromWriterFailure);
      return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(ret));
    } else if (ret == EVENT_RETURN) {
      MUTEX_RELEASE(lock);
      SET_HANDLER(&CacheVC::openReadStartHead);
      return openReadStartHead(event, e);
    } else if (ret == EVENT_RESTART) {
      ink_assert(!write_vc);
      DDbg(dbg_ctl_cache_read_agg, "%p: key: %X lock miss", this, first_key.slice32(1));
      VC_SCHED_WRITER_LOCK_RETRY();
    } else if (ret == EVENT_CONT) {
      ink_assert(!write_vc);
      if (writer_lock_retry < read_while_writer_max_retries(params)) {
        VC_SCHED_WRITER_RETRY(read_while_writer_retry_delay(params));
      } else {
        MUTEX_RELEASE(lock);
        return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(-err));
      }
    } else {
      ink_assert(write_vc);
    }
  } else {
    if (writer_done()) {
      MUTEX_RELEASE(lock);
      DDbg(dbg_ctl_cache_read_agg, "%p: key: %X writer %p has left, continuing as normal read", this, first_key.slice32(1),
           write_vc);
      od       = nullptr;
      write_vc = nullptr;
      SET_HANDLER(&CacheVC::openReadStartHead);
      return openReadStartHead(event, e);
    }
  }
  OpenDirEntry *cod = od;
  od                = nullptr;
  // The writer changes its state under its own mutex only.
  CACHE_TRY_LOCK(writer_lock, write_vc->mutex, mutex->thread_holding);
  if (!writer_lock.is_locked()) {
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X lock miss", this, first_key.slice32(1));
    VC_SCHED_WRITER_LOCK_RETRY();
  }
  // someone is currently writing the document
  if (write_vc->closed < 0) {
    MUTEX_RELEASE(writer_lock);
    MUTEX_RELEASE(lock);
    write_vc = nullptr;
    // writer aborted, continue as if there is no writer
    SET_HANDLER(&CacheVC::openReadStartHead);
    return openReadStartHead(EVENT_IMMEDIATE, nullptr);
  }
  // allow reading from unclosed writer for http requests only.
  ink_assert(frag_type == CACHE_FRAG_TYPE_HTTP || write_vc->closed);
  if (!write_vc->closed && !write_vc->fragment) {
    if (!is_read_while_writer_enabled(params) || frag_type != CACHE_FRAG_TYPE_HTTP ||
        writer_lock_retry >= read_while_writer_max_retries(params)) {
      MUTEX_RELEASE(writer_lock);
      MUTEX_RELEASE(lock);
      return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(-err));
    }
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X writer: closed:%d, fragment:%d, retry: %d", this, first_key.slice32(1),
         write_vc->closed, write_vc->fragment, writer_lock_retry);
    VC_SCHED_WRITER_RETRY(read_while_writer_retry_delay(params));
  }
  MUTEX_RELEASE(lock);

  if (!write_vc->io.ok()) {
    MUTEX_RELEASE(writer_lock);
    return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(-err));
  }
  if (frag_type == CACHE_FRAG_TYPE_HTTP) {
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X http passed stage 1, closed: %d, frag: %d", this, first_key.slice32(1),
         write_vc->closed, write_vc->fragment);
    if (!write_vc->alternate.valid()) {
      MUTEX_RELEASE(writer_lock);
      return openReadFromWriterFailure(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<Event *>(-err));
    }
    alternate.copy(&write_vc->alternate);
    vector.insert(&alternate);
    alternate.object_key_get(&key);
    write_vc->f.readers = 1;
    ATS_PROBE6(cache_rww_reader_attach, stripe->fd, first_key.slice64(0), reinterpret_cast<intptr_t>(this),
               reinterpret_cast<intptr_t>(write_vc), cod->num_writers, write_vc->total_len);
    if (!(write_vc->f.update && write_vc->total_len == 0)) {
      key = write_vc->earliest_key;
      // The writer's own alternate keeps the key of the body it replaces until the writer closes. The user of this reader can
      // base an update on this alternate, so its key has to name the body that its length describes.
      alternate.object_key_set(key);
      if (!write_vc->closed) {
        alternate.object_size_set(write_vc->vio.nbytes);
      } else {
        alternate.object_size_set(write_vc->total_len);
      }
    } else {
      key = write_vc->update_key;
      ink_assert(write_vc->closed);
      DDbg(dbg_ctl_cache_read_agg, "%p: key: %X writer header update", this, first_key.slice32(1));
      // Update case (b) : grab doc_len from the writer's alternate
      doc_len = alternate.object_size_get();
      if (write_vc->update_key == cod->single_doc_key && (cod->move_resident_alt || write_vc->f.rewrite_resident_alt) &&
          write_vc->first_buf.get()) {
        // the resident alternate is being updated and its a
        // header only update. The first_buf of the writer has the
        // document body.
        Doc *doc   = reinterpret_cast<Doc *>(write_vc->first_buf->data());
        writer_buf = new_IOBufferBlock(write_vc->first_buf, doc->data_len(), doc->prefix_len());
        MUTEX_RELEASE(writer_lock);
        ink_assert(doc_len == doc->data_len());
        length            = doc_len;
        f.single_fragment = 1;
        doc_pos           = 0;
        earliest_key      = key;
        dir_clean(&first_dir);
        dir_clean(&earliest_dir);
        SET_HANDLER(&CacheVC::openReadFromWriterMain);
        ts::Metrics::Counter::increment(cache_rsb.read_busy_success);
        ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_busy_success);

        return callcont(CACHE_EVENT_OPEN_READ);
      }
      // want to snarf the new headers from the writer
      // and then continue as if nothing happened
      last_collision = nullptr;
      MUTEX_RELEASE(writer_lock);
      SET_HANDLER(&CacheVC::openReadStartEarliest);
      return openReadStartEarliest(event, e);
    }
  } else {
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X non-http passed stage 1", this, first_key.slice32(1));
    key = write_vc->earliest_key;
  }
  if (write_vc->fragment) {
    doc_len        = write_vc->vio.nbytes;
    last_collision = nullptr;
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X closed: %d, fragment: %d, len: %" PRIu64 " starting first fragment", this,
         first_key.slice32(1), write_vc->closed, write_vc->fragment, doc_len);
    MUTEX_RELEASE(writer_lock);
    // either a header + body update or a new document
    SET_HANDLER(&CacheVC::openReadStartEarliest);
    return openReadStartEarliest(event, e);
  }
  writer_buf    = write_vc->blocks;
  writer_offset = write_vc->offset;
  length        = write_vc->length;
  // copy the vector
  f.single_fragment = !write_vc->fragment; // single fragment doc
  doc_pos           = 0;
  earliest_key      = write_vc->earliest_key;
  ink_assert(earliest_key == key);
  doc_len = write_vc->total_len;
  dir_clean(&first_dir);
  dir_clean(&earliest_dir);
  DDbg(dbg_ctl_cache_read_agg, "%p: key: %X %X: single fragment read", this, first_key.slice32(1), key.slice32(0));
  MUTEX_RELEASE(writer_lock);
  SET_HANDLER(&CacheVC::openReadFromWriterMain);
  ts::Metrics::Counter::increment(cache_rsb.read_busy_success);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_busy_success);
  return callcont(CACHE_EVENT_OPEN_READ);
}

int
CacheVC::openReadFromWriterMain(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  cancel_trigger();
  if (seek_to) {
    vio.ndone = seek_to;
    seek_to   = 0;
  }
  IOBufferBlock *b     = nullptr;
  int64_t        ntodo = vio.ntodo();
  if (ntodo <= 0) {
    return EVENT_CONT;
  }
  if (length < (static_cast<int64_t>(doc_len)) - vio.ndone) {
    DDbg(dbg_ctl_cache_read_agg, "truncation %X", first_key.slice32(1));
    if (is_action_tag_set("cache")) {
      ink_release_assert(false);
    }
    Warning("Document %X truncated at %" PRId64 " of %" PRIu64 ", reading from writer", first_key.slice32(1), vio.ndone, doc_len);
    return calluser(VC_EVENT_ERROR);
  }
  /* its possible that the user did a do_io_close before
     openWriteWriteDone was called. */
  if (length > (static_cast<int64_t>(doc_len)) - vio.ndone) {
    int64_t skip_bytes = length - (doc_len - vio.ndone);
    iobufferblock_skip(writer_buf.get(), &writer_offset, &length, skip_bytes);
  }
  int64_t bytes = length;
  if (bytes > vio.ntodo()) {
    bytes = vio.ntodo();
  }
  if (vio.ndone >= static_cast<int64_t>(doc_len)) {
    ink_assert(bytes <= 0);
    // reached the end of the document and the user still wants more
    return calluser(VC_EVENT_EOS);
  }
  b          = iobufferblock_clone(writer_buf.get(), writer_offset, bytes);
  writer_buf = iobufferblock_skip(writer_buf.get(), &writer_offset, &length, bytes);
  vio.get_writer()->append_block(b);
  vio.ndone += bytes;
  if (vio.ntodo() <= 0) {
    return calluser(VC_EVENT_READ_COMPLETE);
  } else {
    return calluser(VC_EVENT_READ_READY);
  }
}

int
CacheVC::openReadClose(int event, Event * /* e ATS_UNUSED */)
{
  cancel_trigger();
  if (is_io_in_progress()) {
    if (event != AIO_EVENT_DONE) {
      return EVENT_CONT;
    }
    set_io_not_in_progress();
  }
  // begin_read never preserves a single-fragment document, so unless it was marked for evacuation there is no stripe
  // state to release.
  if (f.single_fragment && !f.hit_evacuate) {
    return free_CacheVC(this);
  }
  STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
  if (!lock.is_locked()) {
    VC_SCHED_LOCK_RETRY();
  }
  if (f.hit_evacuate && stripe->dir_valid(&first_dir) && closed > 0) {
    ink_assert(stripe->mutex->thread_holding == this_ethread());
    if (f.single_fragment) {
      stripe->force_evacuate_head(&first_dir, dir_pinned(&first_dir));
    } else if (stripe->dir_valid(&earliest_dir)) {
      stripe->force_evacuate_head(&first_dir, dir_pinned(&first_dir));
      stripe->force_evacuate_head(&earliest_dir, dir_pinned(&earliest_dir));
    }
  }
  stripe->close_read(this);
  return free_CacheVC(this);
}

int
CacheVC::openReadReadDone(int event, Event *e)
{
  Doc *doc = nullptr;

  cancel_trigger();
  if (event == EVENT_IMMEDIATE) {
    return EVENT_CONT;
  }
  set_io_not_in_progress();
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      VC_SCHED_LOCK_RETRY();
    }
    if (event == AIO_EVENT_DONE && !io.ok()) {
      goto Lerror;
    }
    if (last_collision &&        // no missed lock
        stripe->dir_valid(&dir)) // object still valid
    {
      doc = reinterpret_cast<Doc *>(buf->data());
      if (doc->magic != DOC_MAGIC) {
        char tmpstring[CRYPTO_HEX_SIZE];
        if (doc->magic == DOC_CORRUPT) {
          Warning("Middle: Doc checksum does not match for %s", key.toHexStr(tmpstring));
        } else {
          Warning("Middle: Doc magic does not match for %s", key.toHexStr(tmpstring));
        }
        goto Lerror;
      }
      if (doc->key == key) {
        goto LreadMain;
      }
    }
    if (last_collision && dir_offset(&dir) != dir_offset(last_collision)) {
      last_collision = nullptr; // object has been/is being overwritten
    }
    if (stripe->directory.probe(&key, stripe, &dir, &last_collision)) {
      int ret = do_read_call(&key);
      if (ret == EVENT_RETURN) {
        goto Lcallreturn;
      }
      return EVENT_CONT;
    } else if (write_vc) {
      if (writer_done()) {
        last_collision = nullptr;
        while (stripe->directory.probe(&earliest_key, stripe, &dir, &last_collision)) {
          if (dir_offset(&dir) == dir_offset(&earliest_dir)) {
            DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadRead complete: %" PRId64, this, first_key.slice32(1), vio.ndone);
            doc_len = vio.ndone;
            goto Ldone;
          }
        }
        DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadRead writer aborted: %" PRId64, this, first_key.slice32(1), vio.ndone);
        goto Lerror;
      }
      if (writer_lock_retry < read_while_writer_max_retries(params)) {
        DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadRead retrying: %" PRId64, this, first_key.slice32(1), vio.ndone);
        ATS_PROBE6(cache_rww_reader_starve, stripe->fd, reinterpret_cast<intptr_t>(this), first_key.slice64(0), vio.ndone, doc_len,
                   writer_lock_retry);
        VC_SCHED_WRITER_RETRY(read_while_writer_retry_delay(params)); // wait for writer
      } else {
        DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadRead retries exhausted, bailing..: %" PRId64, this, first_key.slice32(1),
             vio.ndone);
        // Not Ldone: a client that does not know the object's size takes EOS for its end. Not Lerror either: the document is
        // not bad, only unfinished, so its directory entry stays.
        goto Lunfinished;
      }
    }
    // fall through for truncated documents
  Lerror: {
    // Keep the lock on stripe->mutex, for dir_delete.
    char tmpstring[CRYPTO_HEX_SIZE];
    if (request.valid()) {
      int         url_length;
      const char *url_text = request.url_get()->string_get_ref(&url_length);
      Warning("Document %s truncated, url[%.*s] .. clearing", earliest_key.toHexStr(tmpstring), url_length, url_text);
    } else {
      Warning("Document %s truncated .. clearing", earliest_key.toHexStr(tmpstring));
    }
    stripe->directory.remove(&earliest_key, stripe, &earliest_dir);
  }
  }
Lunfinished:
  return calluser(VC_EVENT_ERROR);
Ldone:
  return calluser(VC_EVENT_EOS);
Lcallreturn:
  return handleEvent(AIO_EVENT_DONE, nullptr);
LreadMain:
  fragment++;
  doc_pos = doc->prefix_len();
  next_CacheKey(&key, &key);
  SET_HANDLER(&CacheVC::openReadMain);
  return openReadMain(event, e);
}

int
CacheVC::openReadMain(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  cancel_trigger();
  Doc           *doc   = reinterpret_cast<Doc *>(buf->data());
  int64_t        ntodo = vio.ntodo();
  int64_t        bytes = doc->len - doc_pos;
  IOBufferBlock *b     = nullptr;
  if (seek_to) { // handle do_io_pread
    if (seek_to >= doc_len) {
      vio.ndone = doc_len;
      return calluser(VC_EVENT_EOS);
    }
    HTTPInfo::FragOffset *frags = alternate.get_frag_table();
    if (dbg_ctl_cache_seek.on()) {
      char b[CRYPTO_HEX_SIZE], c[CRYPTO_HEX_SIZE];
      Dbg(dbg_ctl_cache_seek, "Seek @ %" PRId64 " in %s from #%d @ %" PRId64 "/%d:%s", seek_to, first_key.toHexStr(b), fragment,
          doc_pos, doc->len, doc->key.toHexStr(c));
    }
    /* Because single fragment objects can migrate to hang off an alt vector
       they can appear to the VC as multi-fragment when they are not really.
       The essential difference is the existence of a fragment table.
    */
    if (frags) {
      int                  target   = 0;
      HTTPInfo::FragOffset next_off = frags[target];
      int                  lfi      = static_cast<int>(alternate.get_frag_offset_count()) - 1;
      ink_assert(lfi >= 0); // because it's not a single frag doc.

      /* Note: frag[i].offset is the offset of the first byte past the
         i'th fragment. So frag[0].offset is the offset of the first
         byte of fragment 1. In addition the # of fragments is one
         more than the fragment table length, the start of the last
         fragment being the last offset in the table.
      */
      if (fragment == 0 || seek_to < frags[fragment - 1] || (fragment <= lfi && frags[fragment] <= seek_to)) {
        // search from frag 0 on to find the proper frag
        while (seek_to >= next_off && target < lfi) {
          next_off = frags[++target];
        }
        if (target == lfi && seek_to >= next_off) {
          ++target;
        }
      } else { // shortcut if we are in the fragment already
        target = fragment;
      }
      if (target != fragment) {
        // Lread will read the next fragment always, so if that
        // is the one we want, we don't need to do anything
        int cfi = fragment;
        --target;
        while (target > fragment) {
          next_CacheKey(&key, &key);
          ++fragment;
        }
        while (target < fragment) {
          prev_CacheKey(&key, &key);
          --fragment;
        }

        if (dbg_ctl_cache_seek.on()) {
          char target_key_str[CRYPTO_HEX_SIZE];
          key.toHexStr(target_key_str);
          DbgPrint(dbg_ctl_cache_seek, "Seek #%d @ %" PRId64 " -> #%d @ %" PRId64 ":%s", cfi, doc_pos, target, seek_to,
                   target_key_str);
        }
        goto Lread;
      }
    }
    doc_pos = doc->prefix_len() + seek_to;
    if (fragment && frags) {
      doc_pos -= static_cast<int64_t>(frags[fragment - 1]);
    }
    vio.ndone = 0;
    seek_to   = 0;
    ntodo     = vio.ntodo();
    bytes     = doc->len - doc_pos;
    if (dbg_ctl_cache_seek.on()) {
      char target_key_str[CRYPTO_HEX_SIZE];
      DbgPrint(dbg_ctl_cache_seek, "Read # %d @ %" PRId64 "/%d for %" PRId64 " %s", fragment, doc_pos, doc->len, bytes,
               key.toHexStr(target_key_str));
    }

    // This shouldn't happen for HTTP assets but it does
    // occasionally in production. This is a temporary fix
    // to clean up broken objects until the root cause can
    // be found. It must be the case that either the fragment
    // offsets are incorrect or a fragment table isn't being
    // created when it should be.
    if (frag_type == CACHE_FRAG_TYPE_HTTP && bytes < 0) {
      char xt[CRYPTO_HEX_SIZE];
      char yt[CRYPTO_HEX_SIZE];

      int         url_length = 0;
      char const *url_text   = nullptr;
      if (request.valid()) {
        url_text = request.url_get()->string_get_ref(&url_length);
      }

      int64_t prev_frag_size = 0;
      if (fragment && frags) {
        prev_frag_size = static_cast<int64_t>(frags[fragment - 1]);
      }

      Warning("cache_seek range request bug: read %s targ %s - %s frag # %d (prev_frag %" PRId64 ") @ %" PRId64 "/%d for %" PRId64
              " tot %" PRId64 " url '%.*s'",
              doc->key.toHexStr(xt), key.toHexStr(yt), f.single_fragment ? "single" : "multi", fragment, prev_frag_size, doc_pos,
              doc->len, bytes, doc->total_len, url_length, url_text);

      doc->magic = DOC_CORRUPT;

      ts::Metrics::Counter::increment(cache_rsb.read_seek_fail);
      ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_seek_fail);

      STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
      if (!lock.is_locked()) {
        SET_HANDLER(&CacheVC::openReadDirDelete);
        VC_SCHED_LOCK_RETRY();
      }

      stripe->directory.remove(&earliest_key, stripe, &earliest_dir);
      goto Lerror;
    }
  }
  if (ntodo <= 0) {
    return EVENT_CONT;
  }
  if (vio.get_writer()->max_read_avail() > vio.get_writer()->water_mark && vio.ndone) { // initiate read of first block
    return EVENT_CONT;
  }
  if ((bytes <= 0) && vio.ntodo() >= 0) {
    goto Lread;
  }
  if (bytes > vio.ntodo()) {
    bytes = vio.ntodo();
  }
  b           = new_IOBufferBlock(buf, bytes, doc_pos);
  b->_buf_end = b->_end;
  vio.get_writer()->append_block(b);
  vio.ndone += bytes;
  doc_pos   += bytes;
  if (vio.ntodo() <= 0) {
    return calluser(VC_EVENT_READ_COMPLETE);
  } else {
    if (calluser(VC_EVENT_READ_READY) == EVENT_DONE) {
      return EVENT_DONE;
    }
    // we have to keep reading until we give the user all the
    // bytes it wanted or we hit the watermark.
    if (vio.ntodo() > 0 && !vio.get_writer()->high_water()) {
      goto Lread;
    }
    return EVENT_CONT;
  }
Lread: {
  if (vio.ndone >= static_cast<int64_t>(doc_len)) {
    // reached the end of the document and the user still wants more
    return calluser(VC_EVENT_EOS);
  }
  last_collision    = nullptr;
  writer_lock_retry = 0;
  // if the state machine calls reenable on the callback from the cache,
  // we set up a schedule_imm event. The openReadReadDone discards
  // EVENT_IMMEDIATE events. So, we have to cancel that trigger and set
  // a new EVENT_INTERVAL event.
  cancel_trigger();
  STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
  if (!lock.is_locked()) {
    SET_HANDLER(&CacheVC::openReadMain);
    VC_SCHED_LOCK_RETRY();
  }
  if (stripe->directory.probe(&key, stripe, &dir, &last_collision)) {
    SET_HANDLER(&CacheVC::openReadReadDone);
    int ret = do_read_call(&key);
    if (ret == EVENT_RETURN) {
      goto Lcallreturn;
    }
    return EVENT_CONT;
  } else if (write_vc) {
    if (writer_done()) {
      last_collision = nullptr;
      while (stripe->directory.probe(&earliest_key, stripe, &dir, &last_collision)) {
        if (dir_offset(&dir) == dir_offset(&earliest_dir)) {
          DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadMain complete: %" PRId64, this, first_key.slice32(1), vio.ndone);
          doc_len = vio.ndone;
          goto Leos;
        }
      }
      DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadMain writer aborted: %" PRId64, this, first_key.slice32(1), vio.ndone);
      goto Lerror;
    }
    DDbg(dbg_ctl_cache_read_agg, "%p: key: %X ReadMain retrying: %" PRId64, this, first_key.slice32(1), vio.ndone);
    SET_HANDLER(&CacheVC::openReadMain);
    VC_SCHED_WRITER_RETRY(read_while_writer_retry_delay(params));
  }
  if (is_action_tag_set("cache")) {
    ink_release_assert(false);
  }
  Warning("Document %X truncated at %" PRId64 " of %" PRIu64 ", missing fragment %X", first_key.slice32(1), vio.ndone, doc_len,
          key.slice32(1));
  // remove the directory entry
  stripe->directory.remove(&earliest_key, stripe, &earliest_dir);
}
Lerror:
  return calluser(VC_EVENT_ERROR);
Leos:
  return calluser(VC_EVENT_EOS);
Lcallreturn:
  return handleEvent(AIO_EVENT_DONE, nullptr);
}

/*
  This code follows CacheVC::openReadStartHead closely,
  if you change this you might have to change that.
*/
int
CacheVC::openReadStartEarliest(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  int  call_result       = 0;
  int  event_result      = 0;
  Doc *doc               = nullptr;
  bool is_recursive_call = false;
  cancel_trigger();
  set_io_not_in_progress();
  if (_action.cancelled) {
    return free_CacheVC(this);
  }
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      VC_SCHED_LOCK_RETRY();
    }
    if (!buf) {
      goto Lread;
    }
    if (!io.ok()) {
      goto Ldone;
    }
    // an object needs to be outside the aggregation window in order to be
    // be evacuated as it is read
    if (!stripe->dir_agg_valid(&dir)) {
      // a directory entry which is no longer valid may have been overwritten
      if (!stripe->dir_valid(&dir)) {
        last_collision = nullptr;
      }
      goto Lread;
    }
    doc = reinterpret_cast<Doc *>(buf->data());
    if (doc->magic != DOC_MAGIC || test_force_corrupt_doc) {
      char tmpstring[CRYPTO_HEX_SIZE];
      if (is_action_tag_set("cache")) {
        ink_release_assert(false);
      }
      if (doc->magic == DOC_CORRUPT) {
        Warning("Earliest: Doc checksum does not match for %s", key.toHexStr(tmpstring));
      } else {
        Warning("Earliest: Doc magic does not match for %s", key.toHexStr(tmpstring));
      }
      // remove the dir entry
      stripe->directory.remove(&key, stripe, &dir);
      // try going through the directory entries again
      // in case the dir entry we deleted doesnt correspond
      // to the key we are looking for. This is possible
      // because of directory collisions
      last_collision = nullptr;
      goto Lread;
    }
    if (!(doc->key == key)) { // collision
      goto Lread;
    }
    // success
    earliest_key = key;
    doc_pos      = doc->prefix_len();
    next_CacheKey(&key, &doc->key);
    stripe->begin_read(this);
    if (stripe->within_hit_evacuate_window(&earliest_dir) &&
        (!cache_config_hit_evacuate_size_limit || doc_len <= static_cast<uint64_t>(cache_config_hit_evacuate_size_limit))) {
      DDbg(dbg_ctl_cache_hit_evac, "dir: %" PRId64 ", write: %" PRId64 ", phase: %d", dir_offset(&earliest_dir),
           stripe->offset_to_vol_offset(stripe->directory.header->write_pos), stripe->directory.header->phase);
      f.hit_evacuate = 1;
    }
    goto Lsuccess;
  Lread:
    if (stripe->directory.probe(&key, stripe, &earliest_dir, &last_collision) ||
        dir_lookaside_probe(&key, stripe, &earliest_dir, nullptr)) {
      dir = earliest_dir;
      if ((call_result = do_read_call(&key)) == EVENT_RETURN) {
        if (this->handler.is<&CacheVC::openReadStartEarliest>()) {
          is_recursive_call = true;
          if (t_read_recursive > MAX_READ_RECURSION_DEPTH) {
            char tmpstring[CRYPTO_HEX_SIZE];
            Error("Too many recursive calls with %s", key.toHexStr(tmpstring));
            goto Ldone;
          }
          ++t_read_recursive;
        }

        goto Lcallreturn;
      }
      return call_result;
    }
    // read has detected that alternate does not exist in the cache.
    // rewrite the vector.
    if (!f.read_from_writer_called && frag_type == CACHE_FRAG_TYPE_HTTP) {
      // don't want any writers while we are evacuating the vector
      if (!stripe->open_write(this, false, 1)) {
        Doc     *doc1 = reinterpret_cast<Doc *>(first_buf->data());
        uint32_t len  = this->load_http_info(write_vector, doc1);
        ink_assert(len == doc1->hlen && write_vector->count() > 0);
        write_vector->remove(alternate_index, true);
        // if the vector had one alternate, delete it's directory entry
        if (len != doc1->hlen || !write_vector->count()) {
          // sometimes the delete fails when there is a race and another read
          // finds that the directory entry has been overwritten
          // (cannot assert on the return value)
          stripe->directory.remove(&first_key, stripe, &first_dir);
        } else {
          buf             = nullptr;
          last_collision  = nullptr;
          write_len       = 0;
          header_len      = write_vector->marshal_length();
          f.evac_vector   = 1;
          f.use_first_key = 1;
          key             = first_key;
          // always use od->first_dir to overwrite a directory.
          // If an evacuation happens while a vector is being updated
          // the evacuator changes the od->first_dir to the new directory
          // that it inserted
          od->first_dir   = first_dir;
          od->writing_vec = true;

          earliest_key.clear();

          // set up this VC as a alternate delete write_vc
          vio.op          = VIO::WRITE;
          total_len       = 0;
          f.update        = 1;
          alternate_index = CACHE_ALT_REMOVED;
          /////////////////////////////////////////////////////////////////
          // change to create a directory entry for a resident alternate //
          // when another alternate does not exist.                      //
          /////////////////////////////////////////////////////////////////
          if (doc1->total_len > 0) {
            od->move_resident_alt = true;
            od->single_doc_key    = doc1->key;
            dir_assign(&od->single_doc_dir, &dir);
            dir_set_tag(&od->single_doc_dir, od->single_doc_key.slice32(2));
          }
          SET_HANDLER(&CacheVC::openReadVecWrite);
          if ((call_result = do_write_call()) == EVENT_RETURN) {
            goto Lcallreturn;
          }
          return call_result;
        }
      }
    }
  // open write failure - another writer, so don't modify the vector
  Ldone:
    if (od) {
      stripe->close_write(this);
    }
  }
  ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  _action.call_back(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<void *>(-ECACHE_NO_DOC));
  return free_CacheVC(this);
Lcallreturn:
  event_result = handleEvent(AIO_EVENT_DONE, nullptr); // hopefully a tail call
  // handleEvent above may free `this` on the recursive failure path, so the
  // depth counter cannot be a CacheVC member. It is a thread-local
  // (t_read_recursive) and remains valid after `this` is gone.
  if (is_recursive_call) {
    --t_read_recursive;
  }
  return event_result;
Lsuccess:
  if (write_vc) {
    ts::Metrics::Counter::increment(cache_rsb.read_busy_success);
    ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_busy_success);
  }
  SET_HANDLER(&CacheVC::openReadMain);
  return callcont(CACHE_EVENT_OPEN_READ);
}

// create the directory entry after the vector has been evacuated
// the volume lock has been taken when this function is called
int
CacheVC::openReadVecWrite(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  cancel_trigger();
  set_io_not_in_progress();
  ink_assert(od);
  od->writing_vec = false;
  if (_action.cancelled) {
    return openWriteCloseDir(EVENT_IMMEDIATE, nullptr);
  }
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      VC_SCHED_LOCK_RETRY();
    }
    if (io.ok()) {
      ink_assert(f.evac_vector);
      ink_assert(frag_type == CACHE_FRAG_TYPE_HTTP);
      ink_assert(!buf);
      f.evac_vector   = false;
      last_collision  = nullptr;
      f.update        = 0;
      alternate_index = CACHE_ALT_INDEX_DEFAULT;
      f.use_first_key = 0;
      vio.op          = VIO::READ;
      stripe->directory.overwrite(&first_key, stripe, &dir, &od->first_dir);
      if (od->move_resident_alt) {
        stripe->directory.insert(&od->single_doc_key, stripe, &od->single_doc_dir);
      }
      stripe->close_write(this);
      vector.clear();
      // Start over rather than select from the vector in memory: selecting can call a plugin, which must not run under the
      // stripe lock, and this case is rare.
      goto Lrestart;
    } else {
      stripe->close_write(this);
    }
  }

  ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  _action.call_back(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<void *>(-ECACHE_ALT_MISS));
  return free_CacheVC(this);
Lrestart:
  SET_HANDLER(&CacheVC::openReadStartHead);
  return openReadStartHead(EVENT_IMMEDIATE, nullptr);
}

/*
  This code follows CacheVC::openReadStartEarliest closely,
  if you change this you might have to change that. Unlike
  openReadStartEarliest, it releases the stripe lock before it
  loads the header and selects the alternate.
*/
int
CacheVC::openReadStartHead(int event, Event *e)
{
  intptr_t err            = ECACHE_NO_DOC;
  Doc     *doc            = nullptr;
  bool     in_evac_window = false;
#ifdef DEBUG
  // For the cache_hit_evac debug line, which is logged after the lock is released.
  off_t evac_write_pos = 0;
  int   evac_phase     = 0;
#endif
  cancel_trigger();
  set_io_not_in_progress();
  if (_action.cancelled) {
    return free_CacheVC(this);
  }
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      VC_SCHED_LOCK_RETRY();
    }
    if (!buf) {
      goto Lread;
    }
    if (!io.ok()) {
      goto Ldone;
    }
    // an object needs to be outside the aggregation window in order to be
    // be evacuated as it is read
    if (!stripe->dir_agg_valid(&dir)) {
      // a directory entry which is no longer valid may have been overwritten
      if (!stripe->dir_valid(&dir)) {
        last_collision = nullptr;
      }
      goto Lread;
    }
    doc = reinterpret_cast<Doc *>(buf->data());
    if (doc->magic != DOC_MAGIC) {
      char tmpstring[CRYPTO_HEX_SIZE];
      if (is_action_tag_set("cache")) {
        ink_release_assert(false);
      }
      if (doc->magic == DOC_CORRUPT) {
        Warning("Head: Doc checksum does not match for %s", key.toHexStr(tmpstring));
      } else {
        Warning("Head: Doc magic does not match for %s", key.toHexStr(tmpstring));
      }
      // remove the dir entry
      stripe->directory.remove(&key, stripe, &dir);
      // try going through the directory entries again
      // in case the dir entry we deleted doesnt correspond
      // to the key we are looking for. This is possible
      // because of directory collisions
      last_collision = nullptr;
      goto Lread;
    }
    if (!(doc->first_key == key)) {
      goto Lread;
    }
    if (f.lookup) {
      goto Lookup;
    }
    earliest_dir = dir;
    // The first fragment is found. Leaving this block releases the stripe lock. The document buffer may be shared
    // with the RAM cache and other readers, but its header was unmarshalled under the stripe lock before the buffer
    // was published, and nothing below writes it. The evacuation window reads the directory header, so read it now,
    // along with the header fields the cache_hit_evac debug line logs in a debug build.
    in_evac_window = stripe->within_hit_evacuate_window(&dir);
#ifdef DEBUG
    if (in_evac_window) {
      evac_write_pos = stripe->offset_to_vol_offset(stripe->directory.header->write_pos);
      evac_phase     = stripe->directory.header->phase;
    }
#endif
    goto Lunlocked;

  Lread:
    // check for collision
    // INKqa07684 - Cache::lookup returns CACHE_EVENT_OPEN_READ_FAILED.
    // don't want to go through this BS of reading from a writer if
    // its a lookup. In this case lookup will fail while the document is
    // being written to the cache.
    OpenDirEntry *cod = stripe->open_read(&key);
    if (cod && !f.read_from_writer_called) {
      if (f.lookup) {
        err = ECACHE_DOC_BUSY;
        goto Ldone;
      }
      od = cod;
      MUTEX_RELEASE(lock);
      SET_HANDLER(&CacheVC::openReadFromWriter);
      return handleEvent(EVENT_IMMEDIATE, nullptr);
    }
    if (stripe->directory.probe(&key, stripe, &dir, &last_collision)) {
      first_dir = dir;
      int ret   = do_read_call(&key);
      if (ret == EVENT_RETURN) {
        goto Lcallreturn;
      }
      return ret;
    }
  }
  // A probe that ran out of collisions falls out of the locked block as a miss.
  goto Ldone;
Lunlocked: {
  // Alternate selection reads the cached request and response headers in place. Those headers may be shared with
  // other readers, so it must not write them, including through lazy caches such as HTTPHdr::url_get().
  CacheHTTPInfo *alternate_tmp;
  if (frag_type == CACHE_FRAG_TYPE_HTTP) {
    uint32_t uml;
    ink_assert(doc->hlen);
    if (!doc->hlen) {
      goto Ldone;
    }
    if ((uml = this->load_http_info(&vector, doc)) != doc->hlen) {
      HTTPCacheAlt *alt        = reinterpret_cast<HTTPCacheAlt *>(doc->hdr());
      int32_t       alt_length = 0;
      // count should be reasonable, as vector is initialized and unlikely to be too corrupted
      // by bad disk data - count should be the number of successfully unmarshalled alts.
      for (int32_t i = 0; i < vector.count(); ++i) {
        CacheHTTPInfo *info = vector.get(i);
        if (info && info->m_alt) {
          alt_length += info->m_alt->m_unmarshal_len;
        }
      }
      Note("OpenReadHead failed for cachekey %X : vector inconsistency - "
           "unmarshalled %d expecting %d in %d (base=%zu, ver=%d:%d) "
           "- vector n=%d size=%d"
           "first alt=%d[%s]",
           key.slice32(0), uml, doc->hlen, doc->len, sizeof(Doc), doc->v_major, doc->v_minor, vector.count(), alt_length,
           static_cast<int>(alt->m_magic),
           (CacheAltMagic::ALIVE == alt->m_magic     ? "alive" :
            CacheAltMagic::MARSHALED == alt->m_magic ? "serial" :
            CacheAltMagic::DEAD == alt->m_magic      ? "dead" :
                                                       "bogus"));
      err = ECACHE_BAD_META_DATA;
      goto Lremove;
    }
    if (cache_config_select_alternate) {
      alternate_index = HttpTransactCache::SelectFromAlternates(&vector, &request, params);
      if (alternate_index < 0) {
        err = ECACHE_ALT_MISS;
        goto Ldone;
      }
    } else {
      alternate_index = 0;
    }
    alternate_tmp = vector.get(alternate_index);
    if (!alternate_tmp->valid()) {
      Note("OpenReadHead failed for cachekey %X : alternate inconsistency", key.slice32(0));
      goto Lremove;
    }

    alternate.copy_shallow(alternate_tmp);
    alternate.object_key_get(&key);
    doc_len = alternate.object_size_get();
    if (key == doc->key) { // is this my data?
      f.single_fragment = doc->single_fragment();
      ink_assert(f.single_fragment); // otherwise need to read earliest
      ink_assert(doc->hlen);
      doc_pos = doc->prefix_len();
      next_CacheKey(&key, &doc->key);
    } else {
      f.single_fragment = false;
    }

    // Now that we have selected an alternate, validate that the content length and object size match
    MIMEField *field = alternate.response_get()->field_find(static_cast<std::string_view>(MIME_FIELD_CONTENT_LENGTH));
    if (field) {
      uint64_t cl = static_cast<uint64_t>(field->value_get_int64());
      if (cl != doc_len) {
        Warning("OpenReadHead failed for cachekey %X : alternate content length doesn't match doc_len %" PRId64 " != %" PRId64,
                key.slice32(0), cl, doc_len);
        ts::Metrics::Counter::increment(cache_rsb.read_invalid);
        ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.read_invalid);
        err = ECACHE_BAD_META_DATA;
        goto Ldone;
      }
    }

  } else {
    next_CacheKey(&key, &doc->key);
    f.single_fragment = doc->single_fragment();
    doc_pos           = doc->prefix_len();
    doc_len           = doc->total_len;
  }

  if (dbg_ctl_cache_read.on()) { // amc debug
    char xt[CRYPTO_HEX_SIZE], yt[CRYPTO_HEX_SIZE];
    DbgPrint(dbg_ctl_cache_read, "CacheReadStartHead - read %s target %s - %s %d of %" PRId64 " bytes, %d fragments",
             doc->key.toHexStr(xt), key.toHexStr(yt), f.single_fragment ? "single" : "multi", doc->len, doc->total_len,
             alternate.get_frag_offset_count());
  }
  // the first fragment might have been gc'ed. Make sure the first
  // fragment is there before returning CACHE_EVENT_OPEN_READ
  // For zero-length documents, don't attempt to read additional fragments.
  if (doc_len == 0 && !f.single_fragment) {
    f.single_fragment = true;
  }
  if (!f.single_fragment) {
    goto Learliest;
  }

  if (in_evac_window &&
      (!cache_config_hit_evacuate_size_limit || doc_len <= static_cast<uint64_t>(cache_config_hit_evacuate_size_limit))) {
    DDbg(dbg_ctl_cache_hit_evac, "dir: %" PRId64 ", write: %" PRId64 ", phase: %d", dir_offset(&dir), evac_write_pos, evac_phase);
    f.hit_evacuate = 1;
  }

  first_buf = buf;
  // begin_read() only preserves the earliest fragment of a multi-fragment document. Those took goto Learliest above,
  // and openReadStartEarliest calls it under the lock.

  goto Lsuccess;
}
Lremove:
  return fail_and_remove_head(err);
Ldone:
  if (!f.lookup) {
    ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
    ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
    _action.call_back(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<void *>(-err));
  } else {
    ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Lookup)].failure);
    ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Lookup)].failure);
    _action.call_back(CACHE_EVENT_LOOKUP_FAILED, reinterpret_cast<void *>(-err));
  }
  return free_CacheVC(this);
Lcallreturn:
  return handleEvent(AIO_EVENT_DONE, nullptr); // hopefully a tail call
Lsuccess:
  SET_HANDLER(&CacheVC::openReadMain);
  return callcont(CACHE_EVENT_OPEN_READ);
Lookup:
  ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Lookup)].success);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Lookup)].success);
  _action.call_back(CACHE_EVENT_LOOKUP, nullptr);
  return free_CacheVC(this);
Learliest:
  first_buf      = buf;
  buf            = nullptr;
  earliest_key   = key;
  last_collision = nullptr;
  SET_HANDLER(&CacheVC::openReadStartEarliest);
  return openReadStartEarliest(event, e);
}

/*
   Fail the read for a bad entry openReadStartHead found after it released the
   stripe lock, and remove the entry, as its DOC_MAGIC check does: the client
   will fetch and store a new copy, which the bad entry, earlier in the bucket
   chain, would hide. If the stripe is free the entry goes before the client
   is called back, so the write the client starts for the new copy cannot
   probe it, read its bad vector and fail. If the stripe is busy the read
   fails first, so the miss does not wait for the lock, and
   openReadHeadRemove removes the entry after; a write that probes before
   then can still fail. Another reader that finds the entry meanwhile may
   fail here too and start its own removal; whichever runs second finds the
   entry gone. key and dir still name the bad entry, since key changes only
   once an alternate is chosen.

   Always returns EVENT_DONE. If the stripe is busy the VC lives on in
   openReadHeadRemove, which returns EVENT_CONT while it waits; this returns
   EVENT_DONE regardless, because the client has had its answer, so a caller
   that runs this synchronously, as Cache::open_read does on a RAM cache hit,
   must not hand the client an Action for this read.
*/
int
CacheVC::fail_and_remove_head(intptr_t err)
{
  ink_assert(!f.lookup);
  // The client must not be called back under the stripe lock.
  ink_assert(stripe->mutex->thread_holding != this_ethread());
  bool removed = false;
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (lock.is_locked()) {
      remove_head_entry();
      removed = true;
    }
  }
  ts::Metrics::Counter::increment(cache_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  ts::Metrics::Counter::increment(stripe->cache_vol->vol_rsb.status[static_cast<int>(CacheOpType::Read)].failure);
  _action.call_back(CACHE_EVENT_OPEN_READ_FAILED, reinterpret_cast<void *>(-err));
  if (removed) {
    return free_CacheVC(this);
  }
  SET_HANDLER(&CacheVC::openReadHeadRemove);
  openReadHeadRemove(EVENT_IMMEDIATE, nullptr);
  return EVENT_DONE;
}

/*
   Remove the directory entry openReadStartHead found bad. The caller holds
   the stripe lock. The entry is removed only if it is still where the read
   found it, so an entry evacuation moved, or a newer copy, stays.
*/
void
CacheVC::remove_head_entry()
{
  ink_assert(stripe->mutex->thread_holding == this_ethread());
  if (!stripe->directory.remove(&key, stripe, &dir)) {
    Dbg(dbg_ctl_cache_read, "remove_head_entry: the entry for cachekey %X had already moved or gone", key.slice32(0));
  }
}

/*
   Remove the bad entry fail_and_remove_head could not remove because the
   stripe was busy, retrying until the lock is free. fail_and_remove_head has
   already failed the read, so this calls nobody back, and the client may be
   gone: it touches only the stripe and this VC.
*/
int
CacheVC::openReadHeadRemove(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  cancel_trigger();
  {
    STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
    if (!lock.is_locked()) {
      VC_SCHED_LOCK_RETRY();
    }
    remove_head_entry();
  }
  return free_CacheVC(this);
}

/*
   Handle a directory delete event in case of some detected corruption.
*/
int
CacheVC::openReadDirDelete(int /* event ATS_UNUSED */, Event * /* e ATS_UNUSED */)
{
  STRIPE_TRY_LOCK(lock, stripe, mutex->thread_holding);
  if (!lock.is_locked()) {
    VC_SCHED_LOCK_RETRY();
  }

  stripe->directory.remove(&earliest_key, stripe, &earliest_dir);
  return calluser(VC_EVENT_ERROR);
}
