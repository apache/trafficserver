/** @file

  A TLS client for unit tests of origin certificate verification, which
  connects through sslNetProcessor.connect_re().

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

#include "ConnectClient.h"

#include "iocore/net/Net.h"
#include "iocore/net/NetProcessor.h"

#include <ostream>
#include <utility>

namespace inknet_test
{
ConnectClient::ConnectClient(sockaddr const *dest) : Continuation(new_ProxyMutex())
{
  _dest.assign(dest);
  SET_HANDLER(&ConnectClient::start);
}

ConnectResult
ConnectClient::connect()
{
  auto result = _done.get_future();
  eventProcessor.schedule_imm(this, ET_NET);
  if (result.wait_for(result_wait_timeout) != std::future_status::ready) {
    return ConnectResult::timed_out;
  }
  return result.get();
}

int
ConnectClient::start(int /* event */, void * /* data */)
{
  SET_HANDLER(&ConnectClient::handle);
  _deadline = this_ethread()->schedule_in(this, HRTIME_SECONDS(connect_deadline.count()));

  Action *connecting = sslNetProcessor.connect_re(this, &_dest.sa, opts);
  if (connecting == nullptr) {
    finish(ConnectResult::handshake_failed);
  } else if (connecting != ACTION_RESULT_DONE && !_connect_answered) {
    _pending_connect = connecting;
  }
  return EVENT_DONE;
}

int
ConnectClient::handle(int event, void *data)
{
  switch (event) {
  case EVENT_INTERVAL:
    _deadline = nullptr;
    finish(ConnectResult::timed_out);
    break;
  case NET_EVENT_OPEN:
    _connect_answered = true;
    _pending_connect  = nullptr;
    start_handshake(static_cast<NetVConnection *>(data));
    break;
  case NET_EVENT_OPEN_FAILED:
    _connect_answered = true;
    _pending_connect  = nullptr;
    finish(ConnectResult::handshake_failed);
    break;
  case VC_EVENT_READ_READY:
  case VC_EVENT_WRITE_READY:
    break;
  case VC_EVENT_WRITE_COMPLETE:
    finish(ConnectResult::handshake_completed);
    break;
  // A stalled handshake is not a rejection, so a test expecting one does not pass on a hang.
  case VC_EVENT_INACTIVITY_TIMEOUT:
  case VC_EVENT_ACTIVE_TIMEOUT:
    finish(ConnectResult::timed_out);
    break;
  default:
    finish(ConnectResult::handshake_failed);
    break;
  }
  return EVENT_CONT;
}

void
ConnectClient::start_handshake(NetVConnection *vc)
{
  _vc = vc;
  _vc->set_active_timeout(HRTIME_SECONDS(handshake_active_timeout.count()));
  _read_buf = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  _vc->do_io_read(this, INT64_MAX, _read_buf);
  _write_buf = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  _write_buf->write("x", 1);
  _vc->do_io_write(this, 1, _write_buf->alloc_reader());
}

void
ConnectClient::finish(ConnectResult result)
{
  if (_reported) {
    return;
  }
  _reported = true;
  if (_deadline != nullptr) {
    _deadline->cancel();
    _deadline = nullptr;
  }
  if (_pending_connect != nullptr) {
    _pending_connect->cancel();
    _pending_connect = nullptr;
  }
  release_connection();
  _result = result;

  // Deleted from a later event, after the callback that reported has unwound.
  SET_HANDLER(&ConnectClient::reclaim);
  this_ethread()->schedule_imm(this);
}

int
ConnectClient::reclaim(int /* event */, void * /* data */)
{
  // The result is published only after the client is deleted, so a test that has its result has nothing left
  // pending on the network thread when the test run shuts that thread down.
  auto done   = std::move(_done);
  auto result = _result;

  delete this;
  done.set_value(result);
  return EVENT_DONE;
}

void
ConnectClient::release_connection()
{
  if (_vc != nullptr) {
    _vc->do_io_close();
    _vc = nullptr;
  }
  free_buffer(_write_buf);
  free_buffer(_read_buf);
}

void
ConnectClient::free_buffer(MIOBuffer *&buf)
{
  if (buf != nullptr) {
    free_MIOBuffer(buf);
    buf = nullptr;
  }
}

std::ostream &
operator<<(std::ostream &os, ConnectResult result)
{
  switch (result) {
  case ConnectResult::handshake_completed:
    return os << "handshake_completed";
  case ConnectResult::handshake_failed:
    return os << "handshake_failed";
  case ConnectResult::timed_out:
    return os << "timed_out";
  }
  return os;
}
} // namespace inknet_test
