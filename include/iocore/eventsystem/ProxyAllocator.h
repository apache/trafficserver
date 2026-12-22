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

/****************************************************************************

  ProxyAllocator.h



*****************************************************************************/
#pragma once

#include <new>
#include <utility>

#include "tscore/ink_platform.h"
#include "tscore/Allocator.h"
#include "tscore/ink_assert.h"

class EThread;

extern int thread_freelist_high_watermark;
extern int thread_freelist_low_watermark;
extern int cmd_disable_pfreelist;

class ProxyAllocator
{
public:
  int   allocated = 0;
  void *freelist  = nullptr;

  ProxyAllocator() = default;
  ~ProxyAllocator();
  ProxyAllocator(ProxyAllocator const &)            = delete;
  ProxyAllocator &operator=(ProxyAllocator const &) = delete;
  ProxyAllocator(ProxyAllocator &&)                 = delete;
  ProxyAllocator &operator=(ProxyAllocator &&)      = delete;

  void
  push(Allocator &allocator, void *item)
  {
    ink_assert(_allocator == nullptr || _allocator == &allocator);
    _allocator                  = &allocator;
    *static_cast<void **>(item) = freelist;
    freelist                    = item;
    ++allocated;
#if TS_USE_ALLOCATOR_METRICS
    allocator.increment_for_free();
#endif
  }

  void *
  pop()
  {
    void *item = freelist;
    freelist   = *static_cast<void **>(item);
    --allocated;
#if TS_USE_ALLOCATOR_METRICS
    _allocator->increment_for_alloc();
#endif
    return item;
  }

  void trim(int keep);

private:
  // The backing allocator must outlive this freelist.
  Allocator *_allocator = nullptr;
};

template <class CAlloc, typename... Args>
typename CAlloc::Value_type *
thread_alloc(CAlloc &a, ProxyAllocator &l, Args &&...args)
{
  if (!cmd_disable_pfreelist && l.freelist) {
    void *v = l.pop();
    ::new (v) typename CAlloc::Value_type(std::forward<Args>(args)...);
    return static_cast<typename CAlloc::Value_type *>(v);
  }
  return a.alloc(std::forward<Args>(args)...);
}

void *thread_alloc(Allocator &a, ProxyAllocator &l);

// Raw IOBuffer blocks use a separate cache because their backing allocator
// is selected by size class in IOBuffer.cc, so no allocator reference is stored here.
struct IOBufferThreadCache {
  int   allocated = 0;
  void *freelist  = nullptr;
};

// IOBuffer data size indices (4K through 32K) that get a per-thread cache in front of
// ioBufAllocator. These carry most per-transaction buffer traffic; larger blocks mostly hold
// body data, are allocated far less often, and would make each cached block expensive to hold.
constexpr int IOBUF_THREAD_CACHE_FIRST_INDEX = 5;
constexpr int IOBUF_THREAD_CACHE_LAST_INDEX  = 8;
constexpr int IOBUF_THREAD_CACHE_CLASSES     = IOBUF_THREAD_CACHE_LAST_INDEX - IOBUF_THREAD_CACHE_FIRST_INDEX + 1;

/** Return every block in @a caches to the global ioBufAllocator freelists. */
void iobuf_thread_cache_drain(IOBufferThreadCache (&caches)[IOBUF_THREAD_CACHE_CLASSES]);

#if 1

// Potentially empty variable arguments -- non-standard GCC way
//
// The thread_alloc() overloads that take a Thread, in Thread.h, use the global allocator when _t is null. The macros
// can't test _t themselves, because GCC rejects comparing this with null, as in EVENT_ALLOC(eventAllocator, this).
#define THREAD_ALLOC(_a, _t, ...)      thread_alloc(::_a, _t, &Thread::_a, ##__VA_ARGS__)
#define THREAD_ALLOC_INIT(_a, _t, ...) thread_alloc(::_a, _t, &Thread::_a, ##__VA_ARGS__)
#define SAFE_THREAD_ALLOC(_a, _t, ...) (_t ? thread_alloc(::_a, _t->_a, ##__VA_ARGS__) : ::_a.alloc(##__VA_ARGS__))

#else

// Potentially empty variable arguments -- Standard C++20 way
//
#define THREAD_ALLOC(_a, _t, ...)      thread_alloc(::_a, _t, &Thread::_a __VA_OPT__(, ) __VA_ARGS__)
#define THREAD_ALLOC_INIT(_a, _t, ...) thread_alloc(::_a, _t, &Thread::_a __VA_OPT__(, ) __VA_ARGS__)

#endif

#define THREAD_FREE(_p, _a, _tin)                                                                  \
  do {                                                                                             \
    ::_a.destroy_if_enabled(_p);                                                                   \
    Thread *_t = (_tin);                                                                           \
    if (_t && !cmd_disable_pfreelist) {                                                            \
      auto &_cache = _t->_a;                                                                       \
      _cache.push(::_a.raw(), _p);                                                                 \
      if (thread_freelist_high_watermark > 0 && _cache.allocated > thread_freelist_high_watermark) \
        _cache.trim(thread_freelist_low_watermark);                                                \
    } else {                                                                                       \
      ::_a.raw().free_void(_p);                                                                    \
    }                                                                                              \
  } while (0)
