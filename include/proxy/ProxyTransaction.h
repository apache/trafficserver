/** @file

  ProxyTransaction - Base class for protocol client/server transactions.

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

#include "proxy/ProxySession.h"
#include <cstdint>
#include <string_view>

class HttpSM;

// Abstract Class for any transaction with-in the HttpSM
class ProxyTransaction : public VConnection
{
public:
  ProxyTransaction() : VConnection(nullptr) {}
  ProxyTransaction(ProxySession *ssn);
  virtual ~ProxyTransaction();

  /// Virtual Methods
  //
  virtual void new_transaction(bool from_early_data = false);
  virtual void attach_transaction(HttpSM *attach_sm);
  virtual bool attach_server_session(PoolableSession *ssession, bool transaction_done = true);
  Action      *adjust_thread(Continuation *cont, int event, void *data);
  virtual void release()          = 0;
  virtual void transaction_done() = 0;

  virtual void set_active_timeout(ink_hrtime timeout_in);
  virtual void set_inactivity_timeout(ink_hrtime timeout_in);
  virtual void set_default_inactivity_timeout(ink_hrtime timeout_in);
  virtual void cancel_inactivity_timeout();
  virtual void cancel_active_timeout();
  virtual bool is_read_closed() const;
  virtual bool expect_send_trailer() const;
  /// @return @c true if this transaction can send an HTTP/2 trailer through
  /// the delayed trailer tunnel. HTTP/1 chunked trailer pass-through is
  /// handled by HttpTunnel and does not use this state query.
  virtual bool can_send_h2_trailer() const;
  virtual void set_expect_send_trailer();
  virtual bool expect_receive_trailer() const;
  virtual void set_expect_receive_trailer();
  /// @return The length of a received trailer that this transaction buffered after the body in
  /// its remote reader, or 0 if there is none. The value does not shrink as the reader is
  /// consumed, so it is accurate only while the trailer is still in the reader.
  virtual int64_t get_received_trailer_length() const;

  virtual bool           supports_direct_header_passing() const;
  virtual bool           is_parsed_receive_header_ready() const;
  virtual const HTTPHdr *parsed_receive_header() const;

  virtual bool has_pending_send_header() const;

  // Implement VConnection interface.
  VIO *do_io_read(Continuation *c, int64_t nbytes = INT64_MAX, MIOBuffer *buf = nullptr) override;
  VIO *do_io_write(Continuation *c = nullptr, int64_t nbytes = INT64_MAX, IOBufferReader *buf = nullptr,
                   bool owner = false) override;
  void do_io_close(int lerrno = -1) override;
  void do_io_shutdown(ShutdownHowTo_t howto) override;
  void reenable(VIO *vio) override;

  /// Virtual Accessors
  //
  virtual int  get_transaction_id() const = 0;
  virtual int  get_transaction_priority_weight() const;
  virtual int  get_transaction_priority_dependence() const;
  virtual bool allow_half_open() const;

  virtual void increment_transactions_stat() = 0;
  virtual void decrement_transactions_stat() = 0;

  virtual NetVConnection *get_netvc() const;
  virtual bool            is_first_transaction() const;
  virtual in_port_t       get_outbound_port() const;
  virtual IpAddr          get_outbound_ip4() const;
  virtual IpAddr          get_outbound_ip6() const;
  virtual void            set_outbound_port(in_port_t port);
  virtual void            set_outbound_ip(swoc::IPAddr const &addr);
  virtual bool            is_outbound_transparent() const;
  virtual void            set_outbound_transparent(bool flag);

  virtual void set_session_active();
  virtual void clear_session_active();

  virtual bool get_half_close_flag() const;
  virtual bool is_chunked_encoding_supported() const;

  // Returns true if there is a request body for this request
  virtual bool has_request_body(int64_t content_length, bool is_chunked_set) const;

  // Worker function to set Connection:close header if appropriate for
  // underlying protocol
  virtual void set_close_connection(HTTPHdr &hdr) const;

  sockaddr const *get_remote_addr() const;

  virtual HTTPVersion get_version(HTTPHdr &hdr) const;

  /// Non-Virtual Methods
  //
  const char *get_protocol_string();
  int         populate_protocol(std::string_view *result, int size) const;
  const char *protocol_contains(std::string_view tag_prefix) const;

  /// Non-Virtual Accessors
  //
  bool is_transparent_passthrough_allowed();
  void set_half_close_flag(bool flag);

  bool debug() const;

  APIHook            *hook_get(TSHttpHookID id) const;
  HttpAPIHooks const *feature_hooks() const;
  bool                has_hooks() const;

  HostResStyle get_host_res_style() const;
  void         set_host_res_style(HostResStyle style);

  const IpAllow::ACL &get_acl() const;

  ProxySession       *get_proxy_ssn();
  ProxySession const *get_proxy_ssn() const;
  PoolableSession    *get_server_session() const;
  HttpSM             *get_sm() const;

  void            set_verified_client_addr(const sockaddr *addr);
  sockaddr const *get_verified_client_addr() const;

  // this is the client address for the transaction, which may not be the same as the connection remote address
  sockaddr const *get_client_addr() const;
  uint16_t        get_client_port() const;

  // This function must return a non-negative number that is different for two in-progress transactions with the same proxy_ssn
  // session.
  //
  virtual void set_rx_error_code(ProxyError e);
  virtual void set_tx_error_code(ProxyError e);

  /** Whether the request on this transaction is known by the protocol layer to
   *  be safe to retry on a fresh origin connection.
   *
   *  The default is @c false. A subclass should return @c true only when the
   *  peer asserts that it did not process the request, as permitted by the
   *  protocol's retry rules -- for example, when an HTTP/2 origin sends a
   *  GOAWAY whose last_stream_id is below this transaction's stream id, or
   *  sends a RST_STREAM with the REFUSED_STREAM error code (RFC 9113 6.8 and
   *  8.7). HttpSM uses this to allow retrying non-idempotent methods that
   *  would otherwise be considered too risky to replay.
   *
   *  @return @c true if HttpSM may safely retry the request on a different
   *          origin connection regardless of method.
   */
  virtual bool is_safe_to_retry() const;

  bool support_sni() const;

  void mark_as_tunnel_endpoint() override;

  /** Emit a best-effort access log entry for a request without an HttpSM.
   *
   * Call this when a malformed request is rejected at the protocol layer
   * (e.g. during HTTP/2 or HTTP/3 header decoding) and no HttpSM was
   * created.  The method populates a NonHttpSmLogData from the
   * session and the partially decoded request, then invokes Log::access.
   * If an HttpSM exists, callers should use the normal transaction logging
   * path instead.
   *
   * @param[in] request The decoded (possibly partial) request header.
   * @param[in] protocol_str Protocol string for the log entry (e.g. "http/2").
   */
  void log_non_http_sm_access(HTTPHdr const *request, const char *protocol_str);

  /// Variables
  //
  HttpSessionAccept::Options upstream_outbound_options; // overwritable copy of options

  IOBufferReader *get_remote_reader();

protected:
  ProxySession   *_proxy_ssn = nullptr;
  HttpSM         *_sm        = nullptr;
  IOBufferReader *_reader    = nullptr;

private:
  struct sockaddr_storage _verified_addr = {};
};

////////////////////////////////////////////////////////////
// INLINE

inline bool
ProxyTransaction::is_transparent_passthrough_allowed()
{
  return upstream_outbound_options.f_transparent_passthrough;
}
inline bool
ProxyTransaction::is_chunked_encoding_supported() const
{
  return _proxy_ssn ? _proxy_ssn->is_chunked_encoding_supported() : false;
}
inline void
ProxyTransaction::set_half_close_flag(bool flag)
{
  if (_proxy_ssn) {
    _proxy_ssn->set_half_close_flag(flag);
  }
}

inline bool
ProxyTransaction::get_half_close_flag() const
{
  return _proxy_ssn ? _proxy_ssn->get_half_close_flag() : false;
}

// What are the debug and hooks_enabled used for?  How are they set?
// Just calling through to proxy session for now
inline bool
ProxyTransaction::debug() const
{
  return _proxy_ssn ? _proxy_ssn->debug() : false;
}

inline APIHook *
ProxyTransaction::hook_get(TSHttpHookID id) const
{
  return _proxy_ssn ? _proxy_ssn->hook_get(id) : nullptr;
}

inline HttpAPIHooks const *
ProxyTransaction::feature_hooks() const
{
  return _proxy_ssn ? _proxy_ssn->feature_hooks() : nullptr;
}

inline bool
ProxyTransaction::has_hooks() const
{
  return _proxy_ssn->has_hooks();
}

inline ProxySession *
ProxyTransaction::get_proxy_ssn()
{
  return _proxy_ssn;
}

inline ProxySession const *
ProxyTransaction::get_proxy_ssn() const
{
  return _proxy_ssn;
}

inline PoolableSession *
ProxyTransaction::get_server_session() const
{
  return _proxy_ssn ? _proxy_ssn->get_server_session() : nullptr;
}

inline HttpSM *
ProxyTransaction::get_sm() const
{
  return _sm;
}

inline const char *
ProxyTransaction::get_protocol_string()
{
  return _proxy_ssn ? _proxy_ssn->get_protocol_string() : nullptr;
}

inline int
ProxyTransaction::populate_protocol(std::string_view *result, int size) const
{
  return _proxy_ssn ? _proxy_ssn->populate_protocol(result, size) : 0;
}

inline const char *
ProxyTransaction::protocol_contains(std::string_view tag_prefix) const
{
  return _proxy_ssn ? _proxy_ssn->protocol_contains(tag_prefix) : nullptr;
}

inline bool
ProxyTransaction::support_sni() const
{
  return _proxy_ssn ? _proxy_ssn->support_sni() : false;
}

inline void
ProxyTransaction::set_active_timeout(ink_hrtime timeout_in)
{
  if (_proxy_ssn) {
    _proxy_ssn->set_active_timeout(timeout_in);
  }
}

inline void
ProxyTransaction::set_inactivity_timeout(ink_hrtime timeout_in)
{
  if (_proxy_ssn) {
    _proxy_ssn->set_inactivity_timeout(timeout_in);
  }
}

inline void
ProxyTransaction::set_default_inactivity_timeout(ink_hrtime timeout_in)
{
  if (_proxy_ssn) {
    _proxy_ssn->set_default_inactivity_timeout(timeout_in);
  }
}

inline void
ProxyTransaction::cancel_inactivity_timeout()
{
  if (_proxy_ssn) {
    _proxy_ssn->cancel_inactivity_timeout();
  }
}

inline void
ProxyTransaction::cancel_active_timeout()
{
  if (_proxy_ssn) {
    _proxy_ssn->cancel_active_timeout();
  }
}

inline bool
ProxyTransaction::supports_direct_header_passing() const
{
  return false;
}

inline bool
ProxyTransaction::is_parsed_receive_header_ready() const
{
  return false;
}

inline const HTTPHdr *
ProxyTransaction::parsed_receive_header() const
{
  return nullptr;
}

inline bool
ProxyTransaction::has_pending_send_header() const
{
  return false;
}

// See if we need to schedule on the primary thread for the transaction or change the thread that is associated with the VC.
// If we reschedule, the scheduled action is returned.  Otherwise, NULL is returned
inline Action *
ProxyTransaction::adjust_thread(Continuation *cont, int event, void *data)
{
  NetVConnection *vc          = this->get_netvc();
  EThread        *this_thread = this_ethread();
  if (vc && vc->thread != this_thread) {
    if (vc->thread->is_event_type(ET_NET)) {
      return vc->thread->schedule_imm(cont, event, data);
    } else { // Not a net thread, take over this thread
      vc->thread = this_thread;
    }
  }
  return nullptr;
}

inline IOBufferReader *
ProxyTransaction::get_remote_reader()
{
  return _reader;
}

inline sockaddr const *
ProxyTransaction::get_remote_addr() const
{
  if (_proxy_ssn) {
    return _proxy_ssn->get_remote_addr();
  } else {
    return nullptr;
  }
}

inline struct sockaddr const *
ProxyTransaction::get_verified_client_addr() const
{
  return reinterpret_cast<const struct sockaddr *>(&_verified_addr);
}

inline sockaddr const *
ProxyTransaction::get_client_addr() const
{
  return _proxy_ssn ? _proxy_ssn->get_client_addr() : nullptr;
}

inline uint16_t
ProxyTransaction::get_client_port() const
{
  return _proxy_ssn ? _proxy_ssn->get_client_port() : 0;
}

inline void
ProxyTransaction::set_verified_client_addr(const sockaddr *addr)
{
  if (addr->sa_family == AF_INET) {
    memcpy(&_verified_addr, addr, sizeof(struct sockaddr_in));
  } else {
    memcpy(&_verified_addr, addr, sizeof(struct sockaddr_in6));
  }
}
