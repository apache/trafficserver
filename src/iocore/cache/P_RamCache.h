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

// Generic Ram Cache interface

#include "iocore/eventsystem/IOBuffer.h"
#include "tscore/CryptoHash.h"

#include <cstring>

class StripeSM;

/** An in-memory cache of documents.

    Each implementation has its own lock, so these can be called from any thread, with the stripe lock or without. That lock is
    only held inside of these calls, and nothing else is locked while it is, so it can be taken under any other lock.
 */
class RamCache
{
public:
  // returns 1 on found/stored, 0 on not found/stored, if provided auxkey1 and auxkey2 must match
  virtual int     get(CryptoHash *key, Ptr<IOBufferData> *ret_data, uint64_t auxkey = 0)                         = 0;
  virtual int     put(CryptoHash *key, IOBufferData *data, uint32_t len, bool copy = false, uint64_t auxkey = 0) = 0;
  virtual int     fixup(const CryptoHash *key, uint64_t old_auxkey, uint64_t new_auxkey)                         = 0;
  virtual int64_t size() const                                                                                   = 0;

  virtual void init(int64_t max_bytes, StripeSM *stripe) = 0;
  virtual ~RamCache(){};

protected:
  // put(copy = true) is the caller's promise that it may mutate its buffer
  // after the put, so buffers are never shared with callers in either
  // direction for such entries: implementations store a private copy on put
  // (copy_data_in) and hand out a private copy on get (copy_data_out).

  // Exact-size private copy of the caller's buffer; block_size() on the
  // result recovers len.
  static Ptr<IOBufferData>
  copy_data_in(IOBufferData *data, uint32_t len)
  {
    Ptr<IOBufferData> d = make_ptr(new_IOBufferData(BUFFER_SIZE_INDEX_FOR_XMALLOC_SIZE(len), DEFAULT_ALLOC));

    memcpy(d->data(), data->data(), len);
    return d;
  }

  // Private copy of a stored buffer to hand to the caller.
  static Ptr<IOBufferData>
  copy_data_out(IOBufferData *data, uint32_t len)
  {
    Ptr<IOBufferData> d = make_ptr(new_IOBufferData(iobuffer_size_to_index(len, MAX_BUFFER_SIZE_INDEX), MEMALIGNED));

    memcpy(d->data(), data->data(), len);
    return d;
  }
};

RamCache *new_RamCacheLRU();
RamCache *new_RamCacheCLFUS();
RamCache *new_RamCacheS3FIFO();

/** Makes a cache that is split by key into parts from @a make_part, so that threads seldom wait for each other.

    The size given to @c init() is divided evenly between the parts. A small cache gets fewer, or only one, so that each has
    space for many objects.
 */
RamCache *new_RamCacheSplit(RamCache *(*make_part)());
