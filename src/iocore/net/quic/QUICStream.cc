/** @file
 *
 *  A brief file description
 *
 *  @par License
 *
 *  Licensed to the Apache Software Foundation (ASF) under one
 *  or more contributor license agreements.  See the NOTICE file
 *  distributed with this work for additional information
 *  regarding copyright ownership.  The ASF licenses this file
 *  to you under the Apache License, Version 2.0 (the
 *  "License"); you may not use this file except in compliance
 *  with the License.  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#include "iocore/net/quic/QUICStream.h"
#include "iocore/net/quic/QUICStreamAdapter.h"

#include <algorithm>

constexpr uint32_t MAX_STREAM_FRAME_OVERHEAD = 24;

QUICStream::QUICStream(QUICConnectionInfoProvider *cinfo, QUICStreamId sid) : _connection_info(cinfo), _id(sid) {}

QUICStream::~QUICStream() {}

size_t
QUICStream::compute_fair_send_budget(size_t num_writable_streams)
{
  if (num_writable_streams <= 1) {
    return MAX_CONNECTION_SEND_BYTES_PER_EVENT;
  }
  return std::clamp(MAX_CONNECTION_SEND_BYTES_PER_EVENT / num_writable_streams, MIN_STREAM_SEND_BYTES_PER_EVENT,
                    MAX_CONNECTION_SEND_BYTES_PER_EVENT);
}

QUICStreamId
QUICStream::id() const
{
  return this->_id;
}

const QUICConnectionInfoProvider *
QUICStream::connection_info()
{
  return this->_connection_info;
}

QUICStreamDirection
QUICStream::direction() const
{
  return QUICTypeUtil::detect_stream_direction(this->_id, this->_connection_info->direction());
}

bool
QUICStream::is_bidirectional() const
{
  return ((this->_id & 0x03) < 0x02);
}

bool
QUICStream::has_no_more_data() const
{
  return this->_has_no_more_data;
}

bool
QUICStream::is_fin_sent() const
{
  return this->_sent_fin;
}

bool
QUICStream::has_data_to_send()
{
  if (this->_adapter == nullptr) {
    return false;
  }

  const bool has_buffered_data = this->_adapter->unread_len() > 0;
  const bool needs_fin         = !this->_sent_fin && this->_adapter->is_eos() && this->_adapter->total_len() == this->_sent_bytes;

  return has_buffered_data || needs_fin;
}

void
QUICStream::set_io_adapter(QUICStreamAdapter *adapter)
{
  this->_adapter = adapter;
}

QUICOffset
QUICStream::final_offset() const
{
  return 0;
}

void
QUICStream::stop_sending(QUICStreamErrorUPtr /* error ATS_UNUSED */)
{
}

void
QUICStream::reset(QUICStreamErrorUPtr /* error ATS_UNUSED */)
{
}

void
QUICStream::on_read()
{
}

void
QUICStream::on_write()
{
  if (this->_connection_info != nullptr) {
    this->_connection_info->on_stream_updated();
  }
}

void
QUICStream::on_eos()
{
}

void
QUICStream::receive_data(QUICStreamIO &stream_io)
{
  uint8_t                    buf[4096];
  bool                       fin       = false;
  bool                       delivered = false;
  ssize_t                    read_len  = 0;
  [[maybe_unused]] ErrorCode error_code{0};

  while ((read_len = stream_io.read_stream(this->_id, buf, sizeof(buf), fin, error_code)) > 0) {
    this->_adapter->write(this->_received_bytes, buf, read_len, fin);
    this->_received_bytes += read_len;
    delivered              = true;
  }

  if (read_len == 0 && fin && !this->_has_no_more_data) {
    this->_adapter->write(this->_received_bytes, buf, 0, true);
    delivered = true;
  }
  this->_has_no_more_data = stream_io.stream_read_finished(this->_id);

  if (delivered) {
    this->_adapter->encourge_read();
  }
}

int64_t
QUICStreamIO::writev_stream(QUICStreamId stream_id, iovec const *iov, int iovcnt, bool fin, ErrorCode &error_code)
{
  if (iovcnt == 0) {
    static constexpr uint8_t empty_data = 0;
    return fin ? this->write_stream(stream_id, &empty_data, 0, true, error_code) : 0;
  }

  int64_t total = 0;
  for (int i = 0; i < iovcnt; ++i) {
    bool const    last = i == iovcnt - 1;
    int64_t const written =
      this->write_stream(stream_id, static_cast<uint8_t const *>(iov[i].iov_base), iov[i].iov_len, fin && last, error_code);
    if (written < 0) {
      return total > 0 ? total : written;
    }
    total += written;
    if (static_cast<size_t>(written) < iov[i].iov_len) {
      break;
    }
  }
  return total;
}

bool
QUICStream::prepare_send(QUICStreamIO &stream_io, size_t max_bytes, SendPlan &plan)
{
  int64_t const len = stream_io.stream_write_capacity(this->_id);
  if (len <= 0) {
    return false;
  }

  const uint64_t total_len = this->_adapter->total_len();

  // The write points straight into the adapter's buffer, so a response's frames, which the HTTP/3 layer builds in
  // separate blocks, go to the backend in one writev_stream() call without being copied here. It is capped to this
  // event's budget and the stream's room.
  plan.iovcnt   = this->_adapter->peek(plan.iov, MAX_SEND_BUFFERS, std::min(max_bytes, static_cast<size_t>(len)), plan.len);
  plan.fin_only = false;
  if (plan.len == 0) {
    if (!this->_sent_fin && this->_adapter->is_eos() && total_len == this->_sent_bytes) {
      plan.fin      = true;
      plan.fin_only = true;
      return true;
    }
    this->_adapter->encourge_write();
    return false;
  }
  // The FIN goes with the write that carries the last of the stream's data.
  plan.fin = total_len == this->_sent_bytes + plan.len;
  return true;
}

bool
QUICStream::complete_send(SendPlan const &plan, int64_t written)
{
  if (written < 0) {
    this->_adapter->encourge_write();
    return false;
  }
  if (plan.fin_only) {
    this->_sent_fin = true;
    return false;
  }

  this->_adapter->consume(written);
  this->_sent_bytes += written;
  if (static_cast<size_t>(written) < plan.len) {
    // The backend took less than offered, so it has no room for more now.
    return false;
  }
  if (plan.fin) {
    this->_sent_fin = true;
  }
  if (!this->has_data_to_send()) {
    this->_adapter->encourge_write();
    return false;
  }
  // With more waiting, the stream goes on: the backend may have regained room while it took this write (OpenSSL's QUIC
  // processes acknowledgements on every write), and prepare_send() asks again. Stopping at the room it had before would
  // leave the rest of the event's budget unused, and the next pass would wait for the next packet or timer.
  return true;
}

int64_t
QUICStream::send_data(QUICStreamIO &stream_io, size_t max_bytes_this_event)
{
  [[maybe_unused]] ErrorCode error_code{0};
  size_t                     written_this_event = 0;
  SendPlan                   plan;

  while (written_this_event < max_bytes_this_event) {
    if (!this->prepare_send(stream_io, max_bytes_this_event - written_this_event, plan)) {
      break;
    }
    int64_t const written = stream_io.writev_stream(this->_id, plan.iov, plan.iovcnt, plan.fin, error_code);
    if (written > 0) {
      written_this_event += static_cast<size_t>(written);
    }
    if (!this->complete_send(plan, written)) {
      break;
    }
  }

  return written_this_event;
}
