/** @file

  Catch based unit tests for the VIO bookkeeping of UnixNetVConnection.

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

#include "../P_UnixNetVConnection.h"

#include <catch2/catch_test_macros.hpp>

namespace
{

// A connection that has never been attached to a NetHandler, plus the buffer a
// caller would hand to do_io_read() or do_io_write().
struct IOFixture {
  UnixNetVConnection *vc  = new UnixNetVConnection();
  MIOBuffer          *buf = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);

  IOFixture() { vc->mutex = new_ProxyMutex(); }

  ~IOFixture()
  {
    free_MIOBuffer(buf);
    delete vc;
  }
};

} // namespace

// Callers cancel a write with do_io_write(nullptr, 0, nullptr) and then free
// the buffer. A reader left in the VIO would point into that freed buffer.
TEST_CASE("Cancelling a write drops the reader from the write VIO", "[net][unixnetvc]")
{
  IOFixture f;

  // Already enabled, so attaching the reader does not need a NetHandler to re-enable the VIO.
  f.vc->write.enabled = 1;
  VIO *vio            = f.vc->do_io_write(nullptr, 1, f.buf->alloc_reader());
  REQUIRE(vio->get_reader() != nullptr);

  vio = f.vc->do_io_write(nullptr, 0, nullptr);
  CHECK(vio->get_reader() == nullptr);
  CHECK(vio->get_writer() == nullptr);
  CHECK(f.vc->write.enabled == 0);
}

TEST_CASE("Cancelling a read drops the writer from the read VIO", "[net][unixnetvc]")
{
  IOFixture f;

  f.vc->read.enabled = 1;
  VIO *vio           = f.vc->do_io_read(nullptr, 1, f.buf);
  REQUIRE(vio->get_writer() == f.buf);

  vio = f.vc->do_io_read(nullptr, 0, nullptr);
  CHECK(vio->get_reader() == nullptr);
  CHECK(vio->get_writer() == nullptr);
  CHECK(f.vc->read.enabled == 0);
}
