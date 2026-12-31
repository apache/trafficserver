/** @file

  A brief file description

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

#pragma once

#include "main.h"

#include "tscore/EventNotify.h"
#include "tscore/ink_config.h"
#include "tscore/ink_hrtime.h"

#if TS_USE_LINUX_IO_URING
#include "iocore/io_uring/IO_URING.h"
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <thread>

class FakeVC : public CacheVC
{
public:
  FakeVC()
  {
    this->buf    = new_IOBufferData(iobuffer_size_to_index(1024, MAX_BUFFER_SIZE_INDEX), MEMALIGNED);
    this->blocks = new_IOBufferBlock();
    this->blocks->set(this->buf.get());
    SET_HANDLER(&FakeVC::handle_call);
  }

  void
  set_test_data(char const *source, int len)
  {
    this->blocks->reset();
    if (len > 1024) {
      throw std::runtime_error{"data length exceeds internal buffer"};
    }
    std::memcpy(this->buf->data(), source, len);
    this->blocks->fill(len);
  }

  void
  set_agg_len(int agg_len)
  {
    this->agg_len = agg_len;
  }

  void
  set_header_len(int header_len)
  {
    this->header_len = header_len;
  }

  void
  set_write_len(int write_len)
  {
    this->write_len = write_len;
    this->total_len = static_cast<std::uint64_t>(write_len);
  }

  void
  set_readers(int readers)
  {
    this->f.readers = readers;
  }

  void
  mark_as_evacuator()
  {
    this->f.evacuator = true;
  }

  int
  handle_call(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    return EVENT_CONT;
  }
};

class WaitingVC final : public FakeVC
{
public:
  WaitingVC(StripeSM *stripe)
  {
    SET_HANDLER(&WaitingVC::handle_call);
    this->stripe = stripe;
    this->dir    = *stripe->directory.dir;
  }

  void
  wait_for_callback()
  {
    this->_notifier.lock();
    while (!this->_got_callback) {
#if TS_USE_LINUX_IO_URING
      // The cache tests make some assumptions that AIO is done on other threads
      // and don't go through the event loop but instead call this.  This means
      // that io_uring ops aren't submitted or serviced.  Having this here
      // gets io_uring going again.
      IOUringContext::local_context()->submit_and_wait(HRTIME_MSECONDS(100));
#else
      this->_notifier.wait();
#endif
    }
    this->_notifier.unlock();
  }

  int
  handle_call(int /* event ATS_UNUSED */, void * /* e ATS_UNUSED */)
  {
    this->_got_callback = true;
    this->_notifier.signal();
    return EVENT_CONT;
  }

private:
  EventNotify _notifier;
  bool        _got_callback{false};
};

/** Keeps a test from ending before the disk writes of its stripe do.

    The thread that did a disk write still uses the stripe after it has called the last writer, so a test that has seen all its
    writers called can not yet destroy the stripe. Declare this after all that such a thread uses.
 */
class DiskWritesGuard
{
public:
  explicit DiskWritesGuard(StripeSM &stripe) : _stripe(stripe) {}
  DiskWritesGuard(DiskWritesGuard const &)            = delete;
  DiskWritesGuard &operator=(DiskWritesGuard const &) = delete;

  ~DiskWritesGuard()
  {
    bool is_idle = false;
    while (!is_idle) {
      Ptr<ProxyMutex> io_mutex;
      {
        SCOPED_MUTEX_LOCK(lock, _stripe.mutex, this_ethread());
        is_idle  = !_stripe.is_io_in_progress() && !_stripe.get_pending_writers().head && !_stripe.sync.head;
        io_mutex = _stripe.io.action.mutex;
      }
      if (is_idle && io_mutex) {
        SCOPED_MUTEX_LOCK(lock, io_mutex, this_ethread()); // It is held for as long as the disk thread handles the write.
      } else if (!is_idle) {
#if TS_USE_LINUX_IO_URING
        IOUringContext::local_context()->submit_and_wait(HRTIME_MSECONDS(1));
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
      }
    }
  }

private:
  StripeSM &_stripe;
};

/* Minimal CacheDisk suitable for constructing a StripeSM in a unit test.
 */
inline void
init_disk(CacheDisk &disk)
{
  disk.path                = static_cast<char *>(ats_malloc(1));
  disk.path[0]             = '\0';
  disk.disk_stripes        = static_cast<DiskStripe **>(ats_malloc(sizeof(DiskStripe *)));
  disk.disk_stripes[0]     = nullptr;
  disk.header              = static_cast<DiskHeader *>(ats_malloc(sizeof(DiskHeader)));
  disk.header->num_volumes = 0;
}

/* Catch test helper to provide a StripeSM with a valid file descriptor.
 *
 * The file will be deleted automatically when the application ends normally.
 * If the StripeSM already has a valid file descriptor, that file will NOT be
 * closed.
 *
 * @param stripe: A StripeSM object with no valid file descriptor.
 * @return The std::FILE* stream if successful, otherwise the Catch test will
 *   be failed at the point of error.
 */
inline std::FILE *
attach_tmpfile_to_stripe(StripeSM &stripe)
{
  auto *file{std::tmpfile()};
  REQUIRE(file != nullptr);
  int fd{fileno(file)};
  REQUIRE(fd != -1);
  stripe.fd = fd;
  return file;
}
