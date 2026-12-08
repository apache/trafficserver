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

#include <atomic>

#include "tscore/ink_config.h"
#include "tscore/ink_platform.h"

struct PollDescriptor;

using EventLoop = PollDescriptor *;

#if TS_USE_EPOLL
#ifndef EPOLLEXCLUSIVE
#define EPOLLEXCLUSIVE 0
#endif
#define EVENTIO_READ  (EPOLLIN | EPOLLET)
#define EVENTIO_WRITE (EPOLLOUT | EPOLLET)
#define EVENTIO_ERROR (EPOLLERR | EPOLLPRI | EPOLLHUP)
#endif
#if TS_USE_KQUEUE
#define INK_EV_EDGE_TRIGGER EV_CLEAR
#include <sys/event.h>
#define INK_EVP_IN    0x001
#define INK_EVP_PRI   0x002
#define INK_EVP_OUT   0x004
#define INK_EVP_ERR   0x010
#define INK_EVP_HUP   0x020
#define EVENTIO_READ  INK_EVP_IN
#define EVENTIO_WRITE INK_EVP_OUT
#define EVENTIO_ERROR (0x010 | 0x002 | 0x020) // ERR PRI HUP
#endif
#if !(TS_USE_EPOLL || TS_USE_KQUEUE)
#error "no event backend - define either TS_USE_EPOLL or TS_USE_KQUEUE"
#endif

/// Unified API for setting and clearing kernel and epoll events.
struct EventIO {
  int fd = -1; ///< file descriptor, often a system port
#if TS_USE_KQUEUE
  int events = 0; ///< a bit mask of enabled events
#endif
  std::atomic<EventLoop> event_loop{nullptr}; ///< the assigned event loop
  bool                   syscall = true;      ///< if false, disable all functionality (for QUIC)

  /** Refresh the existing events (i.e. KQUEUE EV_CLEAR), for edge triggered I/O
     @param events mask of events
     @return int the number of events created, -1 is error
   */
  int refresh(int events);

  /// Remove the kernel or epoll event. Returns 0 on success.
  int stop();

  /// Stop a migrated socket without closing it, removing its old kqueue registrations.
  int stop_for_migration();

  // Process one event that has triggered.
  virtual void process_event(int flags) = 0;

  EventIO() {}
  EventIO(EventIO const &that) : EventIO() { *this = that; }
  EventIO &
  operator=(EventIO const &that)
  {
    fd = that.fd;
#if TS_USE_KQUEUE
    events = that.events;
#endif
    event_loop.store(that.event_loop.load());
    syscall = that.syscall;
    return *this;
  }
  virtual ~EventIO() {}

protected:
  /** The start methods all logically Setup a class to be called
     when a file descriptor is available for read or write.
     The type of the classes vary.  Generally the file descriptor
     is pulled from the class, but there is one option that lets
     the file descriptor be expressed directly.
     @param l the event loop
     @param[in] fd The file descriptor to monitor.
     @param events a mask of flags (for details `man epoll_ctl`)
     @return int the number of events created, -1 is error
   */
  int start_common(EventLoop l, int fd, int events);
};
