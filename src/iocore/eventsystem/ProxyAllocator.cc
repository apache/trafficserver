/** @file

    Implementation of the proxy allocators.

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
#include "iocore/eventsystem/ProxyAllocator.h"
#include "tscore/ink_assert.h"

int        thread_freelist_high_watermark = 512;
int        thread_freelist_low_watermark  = 32;
extern int cmd_disable_pfreelist;

ProxyAllocator::~ProxyAllocator()
{
  if (freelist != nullptr) {
    trim(0);
  }
}

void *
thread_alloc(Allocator &a, ProxyAllocator &l)
{
  if (!cmd_disable_pfreelist && l.freelist) {
    return l.pop();
  }
  return a.alloc_void();
}

void
ProxyAllocator::trim(int keep)
{
  // A cache over its high watermark trims back to the low watermark.
  // Thread teardown passes zero to return every cached block.
  void  *head  = freelist;
  void  *tail  = freelist;
  size_t count = 0;
  while (freelist && allocated > keep) {
    tail     = freelist;
    freelist = *static_cast<void **>(freelist);
    --allocated;
    ++count;
  }

  if (count > 0) {
    // push() has already accounted for these frees.
    _allocator->free_void_bulk(head, tail, count);
  }
}
