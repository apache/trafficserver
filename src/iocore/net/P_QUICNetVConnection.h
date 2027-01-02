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

/****************************************************************************

  QUICNetVConnection.h

  This file implements an I/O Processor for network I/O.


 ****************************************************************************/
#include "P_UnixNetVConnection.h"
#include "iocore/net/QUICSupport.h"
#include "iocore/net/TLSALPNSupport.h"
#include "iocore/net/TLSBasicSupport.h"
#include "iocore/net/TLSEventSupport.h"
#include "iocore/net/TLSSessionResumptionSupport.h"
#include "iocore/net/TLSSNISupport.h"
#include "iocore/net/TLSCertSwitchSupport.h"
#include "iocore/net/UDPConnection.h"
#include "iocore/net/quic/QUICConfig.h"
#include "iocore/net/quic/QUICConnection.h"
#include "iocore/net/quic/QUICConnectionTable.h"
#include "iocore/net/quic/QUICContext.h"
#include "iocore/net/quic/QUICStream.h"
#include "iocore/net/quic/QUICStreamManager.h"
#include "tscore/ink_config.h"
#include "tscore/List.h"

#include <netinet/in.h>
#include <openssl/ssl.h>
#include <string>
#include <unordered_map>
#include <unordered_set>

#if TS_HAS_QUICHE
#include <quiche.h>
#endif

class EThread;
class QUICPacketHandler;
class QUICResetTokenTable;
class QUICConnectionTable;

class QUICNetVConnection : public UnixNetVConnection,
                           public QUICConnection,
                           public RefCountObj,
                           public ALPNSupport,
                           public TLSSNISupport,
                           public TLSSessionResumptionSupport,
                           public TLSCertSwitchSupport,
                           public TLSEventSupport,
                           public TLSBasicSupport,
                           public QUICSupport,
                           public QUICStreamIO
{
  using super = UnixNetVConnection; ///< Parent type.

public:
  QUICNetVConnection();
  ~QUICNetVConnection();
#if TS_HAS_OPENSSL_QUIC
  void                    init(SSL *ssl, QUICPacketHandler *packet_handler);
  void                    set_quic_endpoints(IpEndpoint const &local, IpEndpoint const &remote);
  QUICConnectionErrorUPtr create_openssl_stream(uint64_t flags, QUICStreamId &new_stream_id);

  /** Run the TS_SSL_CLIENT_HELLO_HOOK hooks from the TLS ClientHello callback.
   *
   * Plugins read the ClientHello, which OpenSSL exposes only during that callback, so a hook that
   * reenables the connection later has the remaining hooks run when OpenSSL calls back again.
   *
   * @param[in] ssl The SSL object of the ClientHello callback.
   * @return The SSL_CLIENT_HELLO_* result for the ClientHello callback to return.
   */
  int run_client_hello_hooks(SSL *ssl);

  /// Runs a pass at once, because the listener took in datagrams from this connection's peer.
  void wake_for_datagrams();
#elif TS_HAS_QUICHE
  void init(QUICVersion version, QUICConnectionId peer_cid, QUICConnectionId original_cid, UDPConnection *, QUICPacketHandler *);
  void init(QUICVersion version, QUICConnectionId peer_cid, QUICConnectionId original_cid, QUICConnectionId first_cid,
            QUICConnectionId retry_cid, UDPConnection *, quiche_conn *, QUICPacketHandler *, QUICConnectionTable *ctable, SSL *);
#endif

  // Event handlers
  int acceptEvent(int event, Event *e);
  int state_handshake(int event, Event *e);
  int state_established(int event, Event *e);

  // RefCountObj
  void free() override;

  // NetVConnection
  void set_local_addr() override;

  // NetEvent
  void free_thread(EThread *t) override;

  // UnixNetVConnection
  void    reenable(VIO *vio) override;
  VIO    *do_io_read(Continuation *c, int64_t nbytes, MIOBuffer *buf) override;
  VIO    *do_io_write(Continuation *c, int64_t nbytes, IOBufferReader *buf, bool owner = false) override;
  int     connectUp(EThread *t, int fd) override;
  int64_t load_buffer_and_write(int64_t towrite, MIOBufferAccessor &buf, int64_t &total_written, int &needs) override;

  // NetEvent
  virtual void net_read_io(NetHandler *nh) override;

  // NetVConnection
  int         populate_protocol(std::string_view *results, int n) const override;
  char const *protocol_contains(std::string_view tag) const override;

  // QUICConnection
  QUICStreamManager *stream_manager() override;
  void               close_quic_connection(QUICConnectionErrorUPtr error) override;
  void               reset_quic_connection() override;
  void               handle_received_packet(UDPPacket *packet) override;
  void               ping() override;

  // QUICConnection (QUICConnectionInfoProvider)
  QUICConnectionId        peer_connection_id() const override;
  QUICConnectionId        original_connection_id() const override;
  QUICConnectionId        first_connection_id() const override;
  QUICConnectionId        retry_source_connection_id() const override;
  QUICConnectionId        initial_source_connection_id() const override;
  QUICConnectionId        connection_id() const override;
  std::string_view        cids() const override;
  QUICFiveTuple const     five_tuple() const override;
  uint32_t                pmtu() const override;
  NetVConnectionContext_t direction() const override;
  QUICVersion             negotiated_version() const override;
  std::string_view        negotiated_application_name() const override;
  void                    on_stream_updated() override;
  bool                    is_closed() const override;
  bool                    is_at_anti_amplification_limit() const override;
  bool                    is_address_validation_completed() const override;
  bool                    is_handshake_completed() const override;

  // QUICSupport
  QUICConnection *get_quic_connection() override;

  // QUICStreamIO
  int64_t read_stream(QUICStreamId stream_id, uint8_t *buf, size_t len, bool &fin, QUICStreamIO::ErrorCode &error_code) override;
  bool    stream_read_finished(QUICStreamId stream_id) override;
  int64_t stream_write_capacity(QUICStreamId stream_id) override;
  int64_t write_stream(QUICStreamId stream_id, uint8_t const *buf, size_t len, bool fin,
                       QUICStreamIO::ErrorCode &error_code) override;

  // QUICNetVConnection
  int in_closed_queue = 0;

  // TLSEventSupport
  void            reenable(int event) override;
  Continuation   *getContinuationForTLSEvents() override;
  EThread        *getThreadForTLSEvents() override;
  Ptr<ProxyMutex> getMutexForTLSEvents() override;

  bool shouldDestroy();
  void destroy(EThread *t);
  void remove_connection_ids();

  LINK(QUICNetVConnection, closed_link);
  SLINK(QUICNetVConnection, closed_alink);

protected:
  std::unique_ptr<QUICContext> _context;
  QUICPacketHandler           *_packet_handler = nullptr;

  // UnixNetVConnection
  bool _isReadyToTransferData() const override;

  // TLSBasicSupport
  SSL             *_get_ssl_object() const override;
  ssl_curve_id     _get_tls_curve() const override;
  std::string_view _get_tls_group() const override;
  bool
  _is_tls_handshake_complete() const override
  {
    return this->_handshake_completed;
  }
  std::string _get_tls_offered_signature_algorithms() const override;
  std::string _get_tls_negotiated_signature_algorithm() const override;
  int         _verify_certificate(X509_STORE_CTX *ctx) override;

  // TLSSNISupport
  in_port_t _get_local_port() override;

  // TLSSessionResumptionSupport
  IpEndpoint const &_getCertLookupEndpoint() override;

  // TLSCertSwitchSupport
  bool           _isTryingRenegotiation() const override;
  shared_SSL_CTX _lookupContextByName(std::string const &servername, SSLCertContextType ctxType) override;
  shared_SSL_CTX _lookupContextByIP(SSLCertContextType ctxType) override;

  // TLSEventSupport
  bool
  _is_tunneling_requested() const override
  {
    // FIXME Not Supported
    return false;
  }
  void
  _switch_to_tunneling_mode() override
  {
    // FIXME Not supported
  }
  bool
  _is_handshake_rejected() const override
  {
    // FIXME Not supported
    return false;
  }

private:
  SSL *_ssl;

  QUICConnectionId _peer_quic_connection_id     = QUICConnectionId::ZERO(); // dst cid in local
  QUICConnectionId _peer_old_quic_connection_id = QUICConnectionId::ZERO(); // dst previous cid in local
  QUICConnectionId _original_quic_connection_id = QUICConnectionId::ZERO(); // dst cid of initial packet from client
  QUICConnectionId _first_quic_connection_id =
    QUICConnectionId::ZERO(); // dst cid of initial packet from client without retry token
  QUICConnectionId _retry_source_connection_id   = QUICConnectionId::ZERO(); // src cid used for sending Retry packet
  QUICConnectionId _initial_source_connection_id = QUICConnectionId::ZERO(); // src cid used for Initial packet
  QUICConnectionId _quic_connection_id           = QUICConnectionId::ZERO(); // src cid in local

#if TS_HAS_QUICHE
  QUICConnectionTable *_ctable = nullptr;
#endif

#if TS_HAS_OPENSSL_QUIC
  std::unordered_map<QUICStreamId, SSL *> _openssl_streams;
  // Streams the application has deleted whose SSL objects stay in _openssl_streams until
  // OpenSSL holds nothing more for them.
  std::unordered_set<QUICStreamId> _openssl_draining_streams;
  // Streams whose sending side was reset, or whose connection closed: ATS offers them no
  // more data, though the application may still have some.
  std::unordered_set<QUICStreamId> _openssl_write_closed_streams;
  std::string                      _cid_text;
  std::string                      _negotiated_alpn;

  // The most data OpenSSL may hold for one stream and for the whole connection, counting
  // data not yet sent and data sent but not yet acknowledged.
  uint64_t _max_stream_send_buffer     = 0;
  uint64_t _max_connection_send_buffer = 0;
  // What OpenSSL holds for all of this connection's streams, draining ones included: measured
  // at the start of each pass over the streams and raised by every write during the pass.
  uint64_t _openssl_send_buffered = 0;
  // How many streams that OpenSSL can still write to had data to send at the start of the
  // pass, leaving out streams whose sending side was reset or whose connection closed. They
  // split the connection limit between them. Valid only during a pass.
  size_t _openssl_streams_with_data = 0;
  // Whether _packet_write_ready runs the next pass at once rather than at the end of the interval.
  bool _openssl_event_immediate = false;
#elif TS_HAS_QUICHE
  UDPConnection *_udp_con    = nullptr;
  quiche_conn   *_quiche_con = nullptr;
#endif

  void _bindSSLObject();
  void _unbindSSLObject();

  void   _schedule_packet_write_ready(bool delay = false);
  void   _unschedule_packet_write_ready();
  void   _close_packet_write_ready(Event *data);
  Event *_packet_write_ready = nullptr;

  void _schedule_quiche_timeout();
  void _unschedule_quiche_timeout();
  void _close_quiche_timeout(Event *data);
#if TS_HAS_QUICHE
  Event *_quiche_timeout = nullptr;
#endif

  void _schedule_closing_event();

  void _handle_read_ready();
  void _handle_write_ready();
  void _handle_interval();

#if TS_HAS_OPENSSL_QUIC
  void     _handle_openssl_events();
  void     _accept_openssl_streams();
  void     _process_openssl_streams();
  uint64_t _openssl_stream_held(QUICStreamId stream_id, SSL *stream_ssl);
  bool     _openssl_stream_write_closed(QUICStreamId stream_id, SSL *stream_ssl);
  void     _schedule_openssl_event(bool delay = true);
  void     _unschedule_openssl_event();
  bool     _openssl_connection_closed() const;

  bool _client_hello_rejected = false;
#endif

  void _propagate_event(int event);

  void _switch_to_established_state();

  bool _handshake_completed = false;
  bool _application_started = false;
  void _start_application();

  std::unique_ptr<QUICStreamManager>  _stream_manager  = nullptr;
  std::unique_ptr<QUICApplicationMap> _application_map = nullptr;

  bool _is_verifying_cert = false;
  bool _is_cert_verified  = false;
};

extern ClassAllocator<QUICNetVConnection, false> quicNetVCAllocator;
