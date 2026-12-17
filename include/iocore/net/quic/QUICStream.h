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

#pragma once

#include "tscore/List.h"

#include "iocore/eventsystem/Event.h"
#include "iocore/eventsystem/IOBuffer.h"

#include "iocore/net/quic/QUICConnection.h"
#include "iocore/net/quic/QUICDebugNames.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sys/uio.h>

class QUICStreamAdapter;
class QUICStreamStateListener;

class QUICStreamIO
{
public:
  using ErrorCode = uint64_t;

  virtual ~QUICStreamIO() = default;

  virtual int64_t read_stream(QUICStreamId stream_id, uint8_t *buf, size_t len, bool &fin, ErrorCode &error_code) = 0;
  virtual bool    stream_read_finished(QUICStreamId stream_id)                                                    = 0;
  virtual int64_t stream_write_capacity(QUICStreamId stream_id)                                                   = 0;
  /// Writes up to @a len bytes and returns how many were accepted. When @a fin is set, the FIN is
  /// committed exactly when all @a len bytes are accepted; QUICStream::is_fin_sent() relies on this.
  virtual int64_t write_stream(QUICStreamId stream_id, uint8_t const *buf, size_t len, bool fin, ErrorCode &error_code) = 0;

  /// Writes the @a iovcnt buffers in @a iov to the stream in order, with @a fin after the last byte if all of them are
  /// taken; with no buffers, it sends only the FIN. Returns the bytes taken, which may be fewer than offered, or a
  /// negative value on error. The default hands the buffers to write_stream() one at a time; a backend whose stream
  /// writes are system calls overrides it to make one call.
  virtual int64_t writev_stream(QUICStreamId stream_id, iovec const *iov, int iovcnt, bool fin, ErrorCode &error_code);
};

/**
 * @brief QUIC Stream
 * TODO: This is similar to Http2Stream. Need to think some integration.
 */
class QUICStream
{
public:
  using ErrorCode = uint64_t; //!<  recv/send stream application error codes.

  // Guaranteed per-stream send budget for one write event when many streams are
  // contending for the connection's write path this round.
  static constexpr size_t MIN_STREAM_SEND_BYTES_PER_EVENT = 16 * 1024;
  // Total send budget for one connection's write event, divided across its writable
  // streams by compute_fair_send_budget(). A lone writable stream gets it all.
  static constexpr size_t MAX_CONNECTION_SEND_BYTES_PER_EVENT = 256 * 1024;
  // Most buffers one stream write offers the backend.
  static constexpr int MAX_SEND_BUFFERS = 16;

  /// One stream write prepared by prepare_send() and not yet made.
  struct SendPlan {
    iovec  iov[MAX_SEND_BUFFERS];
    int    iovcnt   = 0;
    size_t len      = 0; ///< Bytes in iov.
    bool   fin      = false;
    bool   fin_only = false; ///< The write carries only the FIN, which comes after all the stream's data was sent.
  };

  /// The most the next UDP aggregate of a connection's write pass may carry after the pass has sent @a sent bytes: what
  /// an aggregate holds (@a aggregate_capacity) or what is left of MAX_CONNECTION_SEND_BYTES_PER_EVENT, whichever is
  /// less, so that a pass stays within that budget. It is 0 when not even one datagram of @a max_udp_payload_size fits,
  /// which ends the pass.
  static constexpr size_t
  next_aggregate_limit(size_t aggregate_capacity, size_t max_udp_payload_size, size_t sent)
  {
    if (sent >= MAX_CONNECTION_SEND_BYTES_PER_EVENT) {
      return 0;
    }
    size_t const limit = std::min(aggregate_capacity, MAX_CONNECTION_SEND_BYTES_PER_EVENT - sent);
    return limit < max_udp_payload_size ? 0 : limit;
  }

  QUICStream() {}
  QUICStream(QUICConnectionInfoProvider *cinfo, QUICStreamId sid);
  virtual ~QUICStream();

  QUICStreamId                      id() const;
  const QUICConnectionInfoProvider *connection_info();
  QUICStreamDirection               direction() const;
  bool                              is_bidirectional() const;
  bool                              has_no_more_data() const;
  bool                              has_data_to_send();
  /// Whether the FIN that ends this stream's send side has been handed to the transport.
  bool is_fin_sent() const;

  QUICOffset final_offset() const;

  void stop_sending(QUICStreamErrorUPtr error);
  void reset(QUICStreamErrorUPtr error);

  void    receive_data(QUICStreamIO &stream_io);
  int64_t send_data(QUICStreamIO &stream_io, size_t max_bytes_this_event);

  /// Prepares the stream's next write of at most @a max_bytes into @a plan, without making it, so that a backend can
  /// make several streams' writes at once. Returns false if there is nothing the stream can write now. The buffers in
  /// @a plan point into the application's write buffer, which the stream's adapter keeps at least until complete_send(). The
  /// stream itself must stay alive until then, so nothing that can close it may happen in between. complete_send() must
  /// come before the stream prepares again.
  bool prepare_send(QUICStreamIO &stream_io, size_t max_bytes, SendPlan &plan);
  /// Records the outcome of the write in @a plan: the backend took @a written bytes, or failed if it is negative.
  /// Returns true if the stream has more to write and the backend took all it was offered, so the stream may write more
  /// within the same event, as far as its budget and the backend's room, which prepare_send() asks for again, allow.
  bool complete_send(SendPlan const &plan, int64_t written);

  // Computes the per-stream send budget for one write event given how many streams
  // are writable this event on this connection. Scales down toward
  // MIN_STREAM_SEND_BYTES_PER_EVENT under contention, up toward
  // MAX_CONNECTION_SEND_BYTES_PER_EVENT when a stream has the write path to itself.
  static size_t compute_fair_send_budget(size_t num_writable_streams);

  /*
   * QUICApplication need to call one of these functions when it process VC_EVENT_*
   */
  void on_read();
  void on_write();
  void on_eos();

  /**
   * Set an adapter to read/write data from/to this stream
   *
   * This is an interface for QUICApplication. An application can set an adapter
   * to access data in the  way the applications wants.
   */
  void set_io_adapter(QUICStreamAdapter *adapter);

  LINK(QUICStream, link);

protected:
  QUICConnectionInfoProvider *_connection_info  = nullptr;
  QUICStreamId                _id               = 0;
  QUICStreamAdapter          *_adapter          = nullptr;
  uint64_t                    _received_bytes   = 0;
  uint64_t                    _sent_bytes       = 0;
  bool                        _has_no_more_data = false;
  bool                        _sent_fin         = false;
};

class QUICStreamStateListener
{
public:
  virtual void on_stream_state_close(const QUICStream *stream) = 0;
  virtual ~QUICStreamStateListener()                           = default; // Some compilers may warn about this.
};

namespace QUICStreamDbgCtl
{
inline DbgCtl &
quic_stream()
{
  static DbgCtl dc{"quic_stream"};
  return dc;
}
inline DbgCtl &
v_quic_stream()
{
  static DbgCtl dc{"v_quic_stream"};
  return dc;
}
inline DbgCtl &
quic_flow_ctrl()
{
  static DbgCtl dc{"quic_flow_ctrl"};
  return dc;
}
inline DbgCtl &
v_quic_flow_ctrl()
{
  static DbgCtl dc{"v_quic_flow_ctrl"};
  return dc;
}

} // namespace QUICStreamDbgCtl

#define QUICStreamDebug(fmt, ...)                                                                                        \
  Dbg(QUICStreamDbgCtl::quic_stream(), "[%s] [%" PRIu64 "] [%s] " fmt, this->_connection_info->cids().data(), this->_id, \
      QUICDebugNames::stream_state(this->_state.get()), ##__VA_ARGS__)

#define QUICVStreamDebug(fmt, ...)                                                                                         \
  Dbg(QUICStreamDbgCtl::v_quic_stream(), "[%s] [%" PRIu64 "] [%s] " fmt, this->_connection_info->cids().data(), this->_id, \
      QUICDebugNames::stream_state(this->_state.get()), ##__VA_ARGS__)

#define QUICStreamFCDebug(fmt, ...)                                                                                         \
  Dbg(QUICStreamDbgCtl::quic_flow_ctrl(), "[%s] [%" PRIu64 "] [%s] " fmt, this->_connection_info->cids().data(), this->_id, \
      QUICDebugNames::stream_state(this->_state.get()), ##__VA_ARGS__)
#define QUICVStreamFCDebug(fmt, ...)                                                                                          \
  Dbg(QUICStreamDbgCtl::v_quic_flow_ctrl(), "[%s] [%" PRIu64 "] [%s] " fmt, this->_connection_info->cids().data(), this->_id, \
      QUICDebugNames::stream_state(this->_state.get()), ##__VA_ARGS__)

extern const uint32_t MAX_STREAM_FRAME_OVERHEAD;
