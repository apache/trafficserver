/** @file

  Http2Stream.h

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

#include "iocore/net/NetTimeout.h"

#include "proxy/http2/HTTP2.h"
#include "proxy/ProxyTransaction.h"
#include "proxy/http2/Http2DebugNames.h"
#include "proxy/http2/Http2DependencyTree.h"
#include "tscore/History.h"
#include "proxy/Milestones.h"

class Http2Stream;
class Http2ConnectionState;

using DependencyTree = Http2DependencyTree::Tree<Http2Stream *>;

enum class Http2StreamMilestone {
  OPEN = 0,
  START_DECODE_HEADERS,
  START_TXN,
  START_ENCODE_HEADERS,
  START_TX_HEADERS_FRAMES,
  START_TX_DATA_FRAMES,
  CLOSE,
  LAST_ENTRY,
};

constexpr bool STREAM_IS_REGISTERED = true;

class Http2Stream : public ProxyTransaction
{
public:
  const int retry_delay = HRTIME_MSECONDS(10);
  using super           = ProxyTransaction; ///< Parent type.

  Http2Stream() {} // Just to satisfy ClassAllocator
  Http2Stream(ProxySession *session, Http2StreamId sid, ssize_t initial_peer_rwnd, ssize_t initial_local_rwnd,
              bool registered_stream);
  ~Http2Stream() override;

  int main_event_handler(int event, void *edata);

  void release() override;
  void reenable(VIO *vio) override;
  void reenable_write();
  void transaction_done() override;

  void
  do_io_shutdown(ShutdownHowTo_t) override
  {
  }
  VIO *do_io_read(Continuation *c, int64_t nbytes, MIOBuffer *buf) override;
  VIO *do_io_write(Continuation *c, int64_t nbytes, IOBufferReader *abuffer, bool owner = false) override;
  void do_io_close(int lerrno = -1) override;

  bool    expect_send_trailer() const override;
  bool    can_send_h2_trailer() const override;
  void    set_expect_send_trailer() override;
  bool    expect_receive_trailer() const override;
  void    set_expect_receive_trailer() override;
  int64_t get_received_trailer_length() const override;

  Http2ErrorCode decode_header_blocks(HpackHandle &hpack_handle, uint32_t maximum_table_size, uint32_t header_field_max_size);
  void           send_headers(Http2ConnectionState &cstate);
  void           initiating_close();
  bool           is_outbound_connection() const;
  bool           is_tunneling() const;
  void           terminate_if_possible();
  void           update_read_request(bool send_update);
  void           update_write_request(bool send_update);

  void                  signal_read_event(int event);
  void                  signal_final_read_event(int event);
  static constexpr auto CALL_UPDATE = true;
  void                  signal_write_event(int event, bool call_update = CALL_UPDATE);

  void restart_sending();
  bool push_promise(URL &url, const MIMEField *accept_encoding);

  // Stream level window size
  // The following peer versions are our accounting of how many bytes we can
  // send to the peer in order to respect their advertised receive window.
  ssize_t        get_peer_rwnd() const;
  Http2ErrorCode increment_peer_rwnd(size_t amount);
  Http2ErrorCode decrement_peer_rwnd(size_t amount);

  // The following local versions are the accounting of how big our receive
  // window is that we have communicated to the peer and which the peer needs
  // to respect when sending us data. We use this for calculating whether the
  // peer has exceeded the window size by sending us too many bytes and we also
  // use this to calculate WINDOW_UPDATE frame increment values to send to the
  // peer.
  ssize_t        get_local_rwnd() const;
  Http2ErrorCode increment_local_rwnd(size_t amount);
  Http2ErrorCode decrement_local_rwnd(size_t amount);

  /////////////////
  // Accessors
  void set_active_timeout(ink_hrtime timeout_in) override;
  void set_inactivity_timeout(ink_hrtime timeout_in) override;
  void cancel_active_timeout() override;
  void cancel_inactivity_timeout() override;
  bool is_active_timeout_expired(ink_hrtime now);
  bool is_inactive_timeout_expired(ink_hrtime now);

  bool is_first_transaction() const override;
  void increment_transactions_stat() override;
  void decrement_transactions_stat() override;
  void set_transaction_id(int new_id);
  int  get_transaction_id() const override;
  int  get_transaction_priority_weight() const override;
  int  get_transaction_priority_dependence() const override;
  bool is_read_closed() const override;

  HTTPHdr *
  get_send_header()
  {
    return &_send_header;
  }

  HTTPHdr const *
  get_receive_header() const
  {
    return &_receive_header;
  }

  void update_read_length(int count);
  void set_read_done();

  void clear_io_events();

  bool            is_state_writeable() const;
  bool            is_closed() const;
  IOBufferReader *get_data_reader_for_send() const;
  void            set_rx_error_code(ProxyError e) override;
  void            set_tx_error_code(ProxyError e) override;

  bool is_safe_to_retry() const override;
  void
  mark_response_received()
  {
    _response_received = true;
  }

  /** Mark this stream as known-not-processed by the origin.
   *
   *  Called by Http2ConnectionState when the origin has explicitly indicated
   *  that this stream's request was not (and will not be) processed -- either
   *  because a GOAWAY arrived whose @c last_stream_id is below this stream's
   *  id, or because a RST_STREAM with REFUSED_STREAM was received for it (RFC
   *  9113 sections 6.8 and 8.7). HttpSM consults @c is_safe_to_retry() when
   *  deciding whether a non-idempotent request may be retried.
   */
  void set_safe_to_retry();

  bool        has_request_body(int64_t content_length, bool is_chunked_set) const override;
  HTTPVersion get_version(HTTPHdr &hdr) const override;

  void mark_milestone(Http2StreamMilestone type);

  void             increment_data_length(uint64_t length);
  bool             payload_length_is_valid() const;
  void             cache_send_request_for_response_validation();
  bool             is_write_vio_done() const;
  int64_t          write_vio_ntodo() const;
  void             update_sent_count(unsigned num_bytes);
  Http2StreamId    get_id() const;
  Http2StreamState get_state() const;
  bool             change_state(uint8_t type, uint8_t flags);
  void             set_peer_rwnd(Http2WindowSize new_size);
  void             set_local_rwnd(Http2WindowSize new_size);
  bool             trailing_header_is_possible() const;
  bool             has_received_header() const;
  bool             is_send_trailer_next() const;
  void             set_trailing_header_is_possible();
  void             set_receive_headers(HTTPHdr &h2_headers);
  void             reset_receive_headers();
  void             reset_send_headers();
  void             set_sent_request_method(int method);
  MIOBuffer       *read_vio_writer() const;
  Ptr<ProxyMutex>  read_vio_mutex() const;
  int64_t          read_vio_read_avail();
  bool             is_read_enabled() const;

  //////////////////
  // Variables
  uint8_t *header_blocks        = nullptr;
  uint32_t header_blocks_length = 0; // total length of header blocks (not include
                                     // Padding or other fields)

  bool receive_end_stream = false;
  bool send_end_stream    = false;

  bool parsing_header_done       = false;
  bool is_first_transaction_flag = false;

  HTTPHdr                    _send_header;
  IOBufferReader            *_send_reader  = nullptr;
  Http2DependencyTree::Node *priority_node = nullptr;

  Http2ConnectionState &get_connection_state();

private:
  Event *send_tracked_event(Event *event, int send_event, VIO *vio);
  void   send_body(bool call_update);
  void   _clear_timers();

  /**
   * Check if this thread is the right thread to process events for this
   * continuation.
   * Return true if the caller can continue event processing.
   */
  bool _switch_thread_if_not_on_right_thread(int event, void *edata);

  NetTimeout       _timeout{};
  HTTPParser       http_parser;
  EThread         *_thread     = nullptr;
  Http2StreamId    _id         = -1;
  Http2StreamState _state      = Http2StreamState::HTTP2_STREAM_STATE_IDLE;
  int64_t          _http_sm_id = -1;
  int              _sent_request_method{-1};

  HTTPHdr _receive_header;
#if TS_USE_MALLOC_ALLOCATOR
  MIOBuffer _receive_buffer{BUFFER_SIZE_INDEX_FOR_XMALLOC_SIZE(4096)};
#else
  MIOBuffer _receive_buffer{BUFFER_SIZE_INDEX_4K};
#endif
  VIO  read_vio;
  VIO  write_vio;
  bool _read_event_paused   = false;         ///< The read VIO is intentionally gated by a zero-byte read.
  int  _deferred_read_event = VC_EVENT_NONE; ///< A final read event that arrived while the consumer had the read VIO disabled.

  bool        _is_read_gated() const;
  static bool _is_final_read_event(int event);

  History<HISTORY_DEFAULT_SIZE>                                                           _history;
  Milestones<Http2StreamMilestone, static_cast<size_t>(Http2StreamMilestone::LAST_ENTRY)> _milestones;

  /** Any headers received while this is true are trailing headers.
   *
   * This is set to true when processing DATA frames are done. Therefore any
   * headers seen after that point are trailing headers. The qualification
   * "possible" is added because the peer may or may not send trailing headers.
   */
  bool _trailing_header_is_possible = false;
  /** The header block, not counting interim responses and trailers, has been handed to the SM.
   *
   * On an origin stream this is the final response header.
   */
  bool _received_header        = false;
  bool _expect_send_trailer    = false;
  bool _expect_receive_trailer = false;
  /** The next header block to send is the trailer, which keeps send_headers_frame() from
   * converting it as a response header. Set by set_expect_send_trailer() once the response header
   * and the body have gone out.
   */
  bool _send_trailer_next = false;
  /** The length of the trailer that send_headers() wrote into _receive_buffer after the body. */
  int64_t _received_trailer_length = 0;

  bool has_body = false;

  /** Whether this is an outbound (toward the origin) connection.
   *
   * We store this upon construction as a cached version of the session's
   * is_outbound() call. In some circumstances we need this value after a
   * session close in which is_outbound is not accessible.
   */
  bool _is_outbound = false;

  /** Whether CONNECT method is used.
   *
   * We cannot buffer outgoing data if this stream is used for tunneling (CONNECT method), because we don't know the
   * protocol used in the tunnel and we cannot expect additional data from (following read event) from the server side
   * without sending the data ATS currently has.
   */
  bool _is_tunneling = false;

  /** Whether the stream has been registered with the connection state. */
  bool _registered_stream = true;

  // Set by Http2ConnectionState when the origin has explicitly indicated
  // (via GOAWAY whose last_stream_id is below this stream's id, or via
  // RST_STREAM with REFUSED_STREAM) that this stream's request was not
  // processed and may be safely retried even for non-idempotent methods.
  // See Http2Stream::is_safe_to_retry / set_safe_to_retry.
  bool _safe_to_retry = false;

  // Any response HEADERS contradict a subsequent not-processed assertion.
  bool _response_received = false;

  // A brief discussion of similar flags and state variables:  _state, closed, terminate_stream
  //
  // _state tracks the HTTP2 state of the stream.  This field completely coincides with the H2 spec.
  //
  // closed is a flag that gets set when the framework indicates that the stream should be shutdown.  This flag
  // is set from either do_io_close, which indicates that the HttpSM is starting the close, or initiating_close,
  // which indicates that the HTTP2 infrastructure is starting the close (e.g. due to the HTTP2 session shutting down
  // or a end of stream frame being received.  The closed flag does not indicate that it is safe to delete the stream
  // immediately. Perhaps the closed flag could be folded into the _state field.
  //
  // terminate_stream flag gets set from the transaction_done() method.  This means that the HttpSM has shutdown.  Now
  // we can delete the stream object.  To ensure that the session and transaction close hooks are executed in the correct order
  // we need to enforce that the stream is not deleted until after the state machine has shutdown.  The reentrancy_count is
  // associated with the terminate_stream flag.  We need to make sure that we don't delete the stream object while we have stream
  // methods on the stack.  The reentrancy count is incremented as we enter the stream event handler.  As we leave the event
  // handler we decrement the reentrancy count, and check to see if the teriminate_stream flag and destroy the object if that is the
  // case.
  // The same pattern is used with HttpSM for object clean up.
  //
  bool closed           = false;
  int  reentrancy_count = 0;
  bool terminate_stream = false;

  uint64_t data_length = 0;
  uint64_t bytes_sent  = 0;

  // Conditional fields must survive _send_header.destroy(). The request
  // method is also captured for requests whose headers require CONTINUATION;
  // the single-HEADERS send path alone does not cover those requests.
  uint64_t _cached_send_conditional_field = 0;

  ssize_t _peer_rwnd  = 0;
  ssize_t _local_rwnd = 0;

  std::array<size_t, 5> _recent_rwnd_increment       = {SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX};
  int                   _recent_rwnd_increment_index = 0;

  Event *cross_thread_event = nullptr;
  Event *read_event         = nullptr;
  Event *write_event        = nullptr;
  Event *_read_vio_event    = nullptr;
  Event *_write_vio_event   = nullptr;
};

extern ClassAllocator<Http2Stream> http2StreamAllocator;

////////////////////////////////////////////////////
// INLINE

inline void
Http2Stream::mark_milestone(Http2StreamMilestone type)
{
  this->_milestones.mark(type);
}

inline bool
Http2Stream::is_write_vio_done() const
{
  return this->write_vio.ntodo() == 0;
}

inline int64_t
Http2Stream::write_vio_ntodo() const
{
  return this->write_vio.ntodo();
}

inline void
Http2Stream::update_sent_count(unsigned num_bytes)
{
  bytes_sent            += num_bytes;
  this->write_vio.ndone += num_bytes;
}

inline Http2StreamId
Http2Stream::get_id() const
{
  return _id;
}

inline int
Http2Stream::get_transaction_id() const
{
  return _id;
}

inline void
Http2Stream::set_transaction_id(int new_id)
{
  _id = new_id;
}

inline Http2StreamState
Http2Stream::get_state() const
{
  return _state;
}

inline void
Http2Stream::set_peer_rwnd(Http2WindowSize new_size)
{
  this->_peer_rwnd = new_size;
}

inline void
Http2Stream::set_local_rwnd(Http2WindowSize new_size)
{
  this->_local_rwnd = new_size;
}

inline bool
Http2Stream::trailing_header_is_possible() const
{
  return _trailing_header_is_possible;
}

/** Whether the header block, not counting interim responses and trailers, has been handed to the SM. */
inline bool
Http2Stream::has_received_header() const
{
  return _received_header;
}

inline void
Http2Stream::set_trailing_header_is_possible()
{
  _trailing_header_is_possible = true;
}

inline void
Http2Stream::set_receive_headers(HTTPHdr &h2_headers)
{
  _receive_header.copy(&h2_headers);
}

inline void
Http2Stream::reset_receive_headers()
{
  this->_receive_header.destroy();
  this->_receive_header.create(HTTPType::RESPONSE);
}

inline void
Http2Stream::reset_send_headers()
{
  this->_send_header.destroy();
  this->_send_header.create(HTTPType::RESPONSE);
}

inline void
Http2Stream::set_sent_request_method(int method)
{
  _sent_request_method = method;
}

// Check entire DATA payload length if content-length: header exists
inline void
Http2Stream::increment_data_length(uint64_t length)
{
  data_length += length;
}

inline void
Http2Stream::cache_send_request_for_response_validation()
{
  // On outbound streams `_send_header` is destroyed in `update_write_request`
  // immediately after the request HEADERS frame is encoded and sent. Capture
  // the request method and the presence of any conditional request headers
  // here so that the response-side `payload_length_is_valid` check can still
  // honor the [RFC 9110] 8.6 payload preclusion rules for HEAD responses and
  // for 304 responses to conditional GETs.
  if (!this->is_outbound_connection() || !_send_header.valid() || _send_header.type_get() != HTTPType::REQUEST) {
    return;
  }
  uint64_t const conditional_mask = (MIME_PRESENCE_IF_UNMODIFIED_SINCE | MIME_PRESENCE_IF_MODIFIED_SINCE | MIME_PRESENCE_IF_RANGE |
                                     MIME_PRESENCE_IF_MATCH | MIME_PRESENCE_IF_NONE_MATCH);
  _sent_request_method            = _send_header.method_get_wksidx();
  _cached_send_conditional_field  = _send_header.presence(conditional_mask);
}

inline bool
Http2Stream::payload_length_is_valid() const
{
  int64_t const content_length = _receive_header.get_content_length();

  // Apply the [RFC 9110] 8.6 / [RFC 7230] 3.3.2 payload preclusion rules to
  // origin responses on outbound streams. The send-side `_send_header` may
  // already have been torn down by this point, so consult the cached
  // request metadata captured by `cache_send_request_for_response_validation`.
  bool is_payload_precluded = false;
  if (this->is_outbound_connection()) {
    if (_sent_request_method == HTTP_WKSIDX_HEAD) {
      is_payload_precluded = true;
    } else if (_sent_request_method == HTTP_WKSIDX_GET && _cached_send_conditional_field != 0) {
      // Conversion consumes :status and populates status_get(). Validation
      // runs both before conversion (HEADERS) and afterwards (DATA).
      HTTPStatus status = _receive_header.status_get();
      if (MIMEField const *const status_field = _receive_header.field_find(PSEUDO_HEADER_STATUS); status_field != nullptr) {
        auto const sv{status_field->value_get()};
        status = http_parse_status(sv.data(), sv.data() + sv.length());
      }
      is_payload_precluded = (status == HTTPStatus::NOT_MODIFIED);
    }
  }

  // Both diagnostics below are driven by peer-supplied framing, so a peer could
  // otherwise emit one log line per stream. Throttle them per call site.
  if (content_length < 0) {
    SiteThrottledWarning("Negative payload length content_length=%" PRId64 " session_id=%" PRId64, content_length,
                         _proxy_ssn->connection_id());
    return false;
  }

  if (content_length != 0 && !is_payload_precluded && static_cast<uint64_t>(content_length) != data_length) {
    SiteThrottledWarning("Bad payload length content_length=%" PRId64 " data_length=%" PRIu64 " session_id=%" PRId64,
                         content_length, data_length, _proxy_ssn->connection_id());
    return false;
  }
  return true;
}

inline bool
Http2Stream::is_state_writeable() const
{
  return _state == Http2StreamState::HTTP2_STREAM_STATE_OPEN || _state == Http2StreamState::HTTP2_STREAM_STATE_HALF_CLOSED_REMOTE ||
         _state == Http2StreamState::HTTP2_STREAM_STATE_RESERVED_LOCAL ||
         (this->is_outbound_connection() && _state == Http2StreamState::HTTP2_STREAM_STATE_IDLE);
}

inline bool
Http2Stream::is_closed() const
{
  return closed;
}

inline bool
Http2Stream::is_first_transaction() const
{
  return is_first_transaction_flag;
}

inline MIOBuffer *
Http2Stream::read_vio_writer() const
{
  return this->read_vio.get_writer();
}

/** The mutex the read VIO's consumer holds while it changes the VIO.

  Anything that reads or updates the read VIO (its buffer, @c ndone, @c nbytes) must hold it as well. For an inbound
  stream it is the stream's own mutex, which HttpSM adopts; for an outbound stream it is the HttpSM's mutex.
 */
inline Ptr<ProxyMutex>
Http2Stream::read_vio_mutex() const
{
  return this->read_vio.mutex;
}

/** Whether @a event ends the read side, so it must go through signal_final_read_event() rather than be dropped. */
inline bool
Http2Stream::_is_final_read_event(int event)
{
  return event == VC_EVENT_READ_COMPLETE || event == VC_EVENT_EOS;
}

inline bool
Http2Stream::_is_read_gated() const
{
  return this->_read_event_paused || this->read_vio.nbytes == 0;
}

inline bool
Http2Stream::is_read_enabled() const
{
  return !this->_is_read_gated() && !this->read_vio.is_disabled();
}

inline void
Http2Stream::_clear_timers()
{
  _timeout.cancel_active_timeout();
  _timeout.cancel_inactive_timeout();
}

inline void
Http2Stream::update_read_length(int count)
{
  ink_assert(read_vio.mutex && read_vio.mutex->thread_holding == this_ethread());
  read_vio.ndone += count;
}

inline void
Http2Stream::set_read_done()
{
  ink_assert(read_vio.mutex && read_vio.mutex->thread_holding == this_ethread());
  if (!this->_read_event_paused) {
    read_vio.nbytes = read_vio.ndone;
  }
}
