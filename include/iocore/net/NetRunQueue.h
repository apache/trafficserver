/** @file

  The per-thread set of NetEvents that are ready to run or waiting to be
  made ready.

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

#include "iocore/net/NetEvent.h"

// Decides which NetEvents a NetHandler runs on each pass: it tracks the ones
// whose I/O can make progress now, and collects the ones other threads have
// enabled since the last pass.
//
// The ready lists hold the NetEvents whose I/O can make progress now. The
// enable lists are the only part other threads may touch: they push onto them
// and then signal the owning thread, which drains them into the ready lists.
// Everything else is confined to the owning thread.
struct NetRunQueue {
  QueM(NetEvent, NetState, read, ready_link) read_ready_list;
  QueM(NetEvent, NetState, write, ready_link) write_ready_list;
  ASLLM(NetEvent, NetState, read, enable_link) read_enable_list;
  ASLLM(NetEvent, NetState, write, enable_link) write_enable_list;

  // Refresh @a ne's read polling, then put it on the read ready list if it is triggered and enabled, or take it off.
  void reschedule_read(NetEvent *ne);
  // Refresh @a ne's write polling, then put it on the write ready list if it is triggered and enabled, or take it off.
  void reschedule_write(NetEvent *ne);
  // Take every NetEvent other threads enabled since the last drain, sync its polling, and move the ones with work to do
  // onto the ready lists.
  void drain_enable_lists();
  // Take @a ne off every ready and enable list, so it is never scheduled again.
  void remove(NetEvent *ne);
  // Whether any NetEvent is ready to run or waiting to be drained from an enable list, so the poll must not block.
  bool has_work();
};

inline void
NetRunQueue::reschedule_read(NetEvent *ne)
{
  ne->ep.refresh(EVENTIO_READ);
  if (ne->read.triggered && ne->read.enabled) {
    read_ready_list.in_or_enqueue(ne);
  } else {
    read_ready_list.remove(ne);
  }
}

inline void
NetRunQueue::reschedule_write(NetEvent *ne)
{
  ne->ep.refresh(EVENTIO_WRITE);
  if (ne->write.triggered && ne->write.enabled) {
    write_ready_list.in_or_enqueue(ne);
  } else {
    write_ready_list.remove(ne);
  }
}

inline bool
NetRunQueue::has_work()
{
  return !read_ready_list.empty() || !write_ready_list.empty() || !read_enable_list.empty() || !write_enable_list.empty();
}
