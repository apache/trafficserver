/** @file

  OpenSSL native QUIC NetVConnection support.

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

#include "P_SSLUtils.h"
#include "P_QUICNetVConnection.h"
#include "P_QUICPacketHandler.h"
#include "P_UnixNet.h"
#include "api/APIHook.h"
#include "iocore/eventsystem/EThread.h"
#include "iocore/net/QUICMultiCertConfigLoader.h"
#include "iocore/net/SSLAPIHooks.h"
#include "iocore/net/quic/QUICApplicationMap.h"
#include "iocore/net/quic/QUICEvents.h"
#include "iocore/net/quic/QUICGlobals.h"
#include "iocore/net/quic/QUICStream.h"
#include "iocore/net/quic/QUICStreamManager.h"
#include "tscore/ink_config.h"

#include <openssl/err.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

namespace
{
constexpr ink_hrtime OPENSSL_QUIC_EVENT_INTERVAL = HRTIME_MSECONDS(2);

// The least a stream's share of the connection send limit can fall to, so that a connection
// with many streams still hands OpenSSL each one's data in useful amounts. Past this floor
// the shares add up to more than the limit, which then decides alone, in pass order.
constexpr uint64_t OPENSSL_MIN_STREAM_SEND_SHARE = 16 * 1024;

DbgCtl dbg_ctl_quic_net{"quic_net"};
DbgCtl dbg_ctl_v_quic_net{"v_quic_net"};

class OpenSSLQUICStreamManager : public QUICStreamManager
{
public:
  OpenSSLQUICStreamManager(QUICContext *context, QUICApplicationMap *app_map, QUICNetVConnection *vc)
    : QUICStreamManager(context, app_map), _vc(vc)
  {
  }

  QUICConnectionErrorUPtr
  create_uni_stream(QUICStreamId &new_stream_id) override
  {
    return this->_vc->create_openssl_stream(SSL_STREAM_FLAG_UNI | SSL_STREAM_FLAG_NO_BLOCK, new_stream_id);
  }

  QUICConnectionErrorUPtr
  create_bidi_stream(QUICStreamId &new_stream_id) override
  {
    return this->_vc->create_openssl_stream(SSL_STREAM_FLAG_NO_BLOCK, new_stream_id);
  }

private:
  QUICNetVConnection *_vc = nullptr;
};

} // end anonymous namespace

#define QUICConDebug(fmt, ...)  Dbg(dbg_ctl_quic_net, "[%s] " fmt, this->cids().data(), ##__VA_ARGS__)
#define QUICConVDebug(fmt, ...) Dbg(dbg_ctl_v_quic_net, "[%s] " fmt, this->cids().data(), ##__VA_ARGS__)

ClassAllocator<QUICNetVConnection, false> quicNetVCAllocator("quicNetVCAllocator");

QUICNetVConnection::QUICNetVConnection()
{
  this->_set_service(static_cast<ALPNSupport *>(this));
  this->_set_service(static_cast<TLSBasicSupport *>(this));
  this->_set_service(static_cast<TLSEventSupport *>(this));
  this->_set_service(static_cast<TLSCertSwitchSupport *>(this));
  this->_set_service(static_cast<TLSSNISupport *>(this));
  this->_set_service(static_cast<TLSSessionResumptionSupport *>(this));
  this->_set_service(static_cast<QUICSupport *>(this));
}

QUICNetVConnection::~QUICNetVConnection() {}

void
QUICNetVConnection::init(SSL *ssl, QUICPacketHandler *packet_handler)
{
  SET_HANDLER(&QUICNetVConnection::acceptEvent);

  this->_ssl                          = ssl;
  this->_packet_handler               = packet_handler;
  this->_quic_connection_id           = QUICConnectionId::random();
  this->_initial_source_connection_id = this->_quic_connection_id;
  this->_cid_text                     = this->_quic_connection_id.hex();

  SSL_set_ex_data(ssl, QUIC::ssl_quic_qc_index, static_cast<QUICConnection *>(this));
  SSL_set_blocking_mode(ssl, 0);
  SSL_set_event_handling_mode(ssl, SSL_VALUE_EVENT_HANDLING_MODE_IMPLICIT);
  SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
  SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE);

  QUICConfig::scoped_config params;
  SSL_set_feature_request_uint(ssl, SSL_VALUE_QUIC_IDLE_TIMEOUT, params->no_activity_timeout_in());
  SSL_set_feature_request_uint(ssl, SSL_VALUE_QUIC_STREAM_BIDI_LOCAL_AVAIL, params->initial_max_streams_bidi_in());
  SSL_set_feature_request_uint(ssl, SSL_VALUE_QUIC_STREAM_UNI_LOCAL_AVAIL, params->initial_max_streams_uni_in());

  this->_max_stream_send_buffer     = params->max_stream_send_buffer();
  this->_max_connection_send_buffer = params->max_connection_send_buffer();
  this->_openssl_send_buffered      = 0;
  this->_openssl_streams_with_data  = 0;

  this->_bindSSLObject();
  if (auto const servername = quic_sni_server_name(ssl); !servername.empty()) {
    this->set_sni_server_name(servername);
  }
}

void
QUICNetVConnection::set_quic_endpoints(IpEndpoint const &local, IpEndpoint const &remote)
{
  this->local_addr      = local;
  this->remote_addr     = remote;
  this->got_local_addr  = true;
  this->got_remote_addr = true;
}

QUICConnectionErrorUPtr
QUICNetVConnection::create_openssl_stream(uint64_t flags, QUICStreamId &new_stream_id)
{
  if (this->_ssl == nullptr) {
    return std::make_unique<QUICConnectionError>(QUICTransErrorCode::INTERNAL_ERROR, "QUIC connection is not initialized");
  }

  SSL *stream_ssl = SSL_new_stream(this->_ssl, flags);
  if (stream_ssl == nullptr) {
    return std::make_unique<QUICConnectionError>(QUICTransErrorCode::INTERNAL_ERROR, "Failed to create QUIC stream");
  }

  SSL_set_blocking_mode(stream_ssl, 0);
  SSL_set_event_handling_mode(stream_ssl, SSL_VALUE_EVENT_HANDLING_MODE_IMPLICIT);
  SSL_set_mode(stream_ssl, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);

  new_stream_id = SSL_get_stream_id(stream_ssl);
  this->_openssl_streams.emplace(new_stream_id, stream_ssl);

  [[maybe_unused]] QUICConnectionError err;
  this->_stream_manager->create_stream(new_stream_id, err);

  return nullptr;
}

void
QUICNetVConnection::free()
{
  this->free_thread(this_ethread());
}

void
QUICNetVConnection::remove_connection_ids()
{
}

void
QUICNetVConnection::destroy(EThread *t)
{
  QUICConDebug("Destroy connection");
  if (from_accept_thread) {
    quicNetVCAllocator.free(this);
  } else {
    THREAD_FREE(this, quicNetVCAllocator, t);
  }
}

void
QUICNetVConnection::set_local_addr()
{
}

void
QUICNetVConnection::free_thread(EThread * /* t ATS_UNUSED */)
{
  QUICConDebug("Free connection, %zu stream objects still held, %zu of them draining", this->_openssl_streams.size(),
               this->_openssl_draining_streams.size());

  this->_unschedule_openssl_event();

  for (auto &[stream_id, stream_ssl] : this->_openssl_streams) {
    SSL_free(stream_ssl);
  }
  this->_openssl_streams.clear();
  this->_openssl_draining_streams.clear();
  this->_openssl_write_closed_streams.clear();

  if (this->_ssl != nullptr) {
    this->_unbindSSLObject();
    SSL_free(this->_ssl);
    this->_ssl = nullptr;
  }

  this->_application_map.reset();
  this->_stream_manager.reset();

  super::clear();
  ALPNSupport::clear();
  TLSBasicSupport::clear();
  TLSEventSupport::clear();
  TLSSNISupport::_clear();
  TLSCertSwitchSupport::_clear();
  this->_client_hello_rejected = false;

  if (this->_packet_handler != nullptr) {
    this->_packet_handler->close_connection(this);
    this->_packet_handler = nullptr;
  }
}

void
QUICNetVConnection::reenable(VIO * /* vio ATS_UNUSED */)
{
}

int
QUICNetVConnection::state_handshake(int event, Event *data)
{
  if (data == this->_packet_write_ready) {
    this->_packet_write_ready = nullptr;
  }

  switch (event) {
  case EVENT_IMMEDIATE:
  case EVENT_INTERVAL:
  case QUIC_EVENT_PACKET_READ_READY:
  case QUIC_EVENT_PACKET_WRITE_READY:
    this->_handle_openssl_events();
    break;
  case VC_EVENT_EOS:
  case VC_EVENT_ERROR:
  case VC_EVENT_ACTIVE_TIMEOUT:
  case VC_EVENT_INACTIVITY_TIMEOUT:
    this->_unschedule_openssl_event();
    this->_propagate_event(event);
    this->closed = 1;
    this->rearm_timer();
    break;
  default:
    QUICConDebug("Unhandled event: %d", event);
    break;
  }

  if (this->closed != 1 && SSL_is_init_finished(this->_ssl)) {
    this->_switch_to_established_state();
    this->_handle_openssl_events();
  }

  if (this->closed != 1 && this->_openssl_connection_closed()) {
    this->_schedule_closing_event();
  } else if (this->closed != 1) {
    this->_schedule_openssl_event();
  }

  return EVENT_DONE;
}

int
QUICNetVConnection::state_established(int event, Event *data)
{
  if (this->_ssl == nullptr) {
    return EVENT_DONE;
  }

  if (data == this->_packet_write_ready) {
    this->_packet_write_ready = nullptr;
  }

  switch (event) {
  case EVENT_IMMEDIATE:
  case EVENT_INTERVAL:
  case QUIC_EVENT_PACKET_READ_READY:
  case QUIC_EVENT_PACKET_WRITE_READY:
    this->_handle_openssl_events();
    break;
  case VC_EVENT_EOS:
  case VC_EVENT_ERROR:
  case VC_EVENT_ACTIVE_TIMEOUT:
  case VC_EVENT_INACTIVITY_TIMEOUT:
    this->_unschedule_openssl_event();
    this->_propagate_event(event);
    this->closed = 1;
    this->rearm_timer();
    break;
  default:
    QUICConDebug("Unhandled event: %d", event);
    break;
  }

  if (this->closed != 1 && this->_openssl_connection_closed()) {
    this->_schedule_closing_event();
  } else if (this->closed != 1) {
    this->_schedule_openssl_event();
  }

  return EVENT_DONE;
}

void
QUICNetVConnection::_switch_to_established_state()
{
  QUICConDebug("Enter state_connection_established");
  this->_record_tls_handshake_end_time();
  this->_update_end_of_handshake_stats();
  SET_HANDLER(&QUICNetVConnection::state_established);
  this->_handshake_completed = true;
  this->_start_application();
}

void
QUICNetVConnection::_start_application()
{
  if (this->_application_started) {
    return;
  }

  this->_application_started = true;

  unsigned char const *app_name     = nullptr;
  unsigned int         app_name_len = 0;
  SSL_get0_alpn_selected(this->_ssl, &app_name, &app_name_len);

  if (app_name == nullptr || app_name_len == 0) {
    app_name     = reinterpret_cast<unsigned char const *>(IP_PROTO_TAG_HTTP_QUIC.data());
    app_name_len = IP_PROTO_TAG_HTTP_QUIC.size();
  }

  this->_negotiated_alpn.assign(reinterpret_cast<char const *>(app_name), app_name_len);
  this->set_negotiated_protocol_id(this->_negotiated_alpn);

  if (netvc_context == NET_VCONNECTION_IN) {
    if (this->setSelectedProtocol(app_name, app_name_len)) {
      this->endpoint()->handleEvent(NET_EVENT_ACCEPT, this);
    }
  } else {
    this->action_.continuation->handleEvent(NET_EVENT_OPEN, this);
  }
}

void
QUICNetVConnection::_propagate_event(int event)
{
  QUICConVDebug("Propagating: %d", event);
  if (this->read.vio.cont && this->read.vio.mutex == this->read.vio.cont->mutex) {
    this->read.vio.cont->handleEvent(event, &this->read.vio);
  } else if (this->write.vio.cont && this->write.vio.mutex == this->write.vio.cont->mutex) {
    this->write.vio.cont->handleEvent(event, &this->write.vio);
  } else {
    QUICConVDebug("Session does not exist");
  }
}

bool
QUICNetVConnection::shouldDestroy()
{
  return this->refcount() == 0;
}

VIO *
QUICNetVConnection::do_io_read(Continuation *c, int64_t nbytes, MIOBuffer *buf)
{
  auto vio           = super::do_io_read(c, nbytes, buf);
  this->read.enabled = 1;
  return vio;
}

VIO *
QUICNetVConnection::do_io_write(Continuation *c, int64_t nbytes, IOBufferReader *buf, bool /* owner ATS_UNUSED */)
{
  auto vio            = super::do_io_write(c, nbytes, buf);
  this->write.enabled = 1;
  this->_schedule_openssl_event(false);
  return vio;
}

int
QUICNetVConnection::acceptEvent(int event, Event *e)
{
  EThread    *t = (e == nullptr) ? this_ethread() : e->ethread;
  NetHandler *h = get_NetHandler(t);

  MUTEX_TRY_LOCK(lock, h->mutex, t);
  if (!lock.is_locked()) {
    // The event system always hands over a non-null Event, so @a e is only null if this is called
    // directly, which pairs with EVENT_NONE. Reschedule on the thread in that case rather than
    // dereferencing @a e.
    if (event == EVENT_NONE || e == nullptr) {
      t->schedule_in(this, HRTIME_MSECONDS(net_retry_delay));
      return EVENT_DONE;
    } else {
      e->schedule_in(HRTIME_MSECONDS(net_retry_delay));
      return EVENT_CONT;
    }
  }

  this->_context         = std::make_unique<QUICContext>(this);
  this->_application_map = std::make_unique<QUICApplicationMap>();
  this->_stream_manager  = std::make_unique<OpenSSLQUICStreamManager>(this->_context.get(), this->_application_map.get(), this);

  ink_assert(this->thread == this_ethread());

  if (h->startIO(this) < 0) {
    this->free_thread(t);
    return EVENT_DONE;
  }

  this->read.enabled  = 1;
  this->write.enabled = 1;

  SET_HANDLER(&QUICNetVConnection::state_handshake);

  nh->startCop(this);
  this->set_default_inactivity_timeout(0);

  if (inactivity_timeout_in) {
    this->set_inactivity_timeout(inactivity_timeout_in);
  }

  if (active_timeout_in) {
    set_active_timeout(active_timeout_in);
  }

  action_.continuation->handleEvent(NET_EVENT_ACCEPT, this);
  this->_schedule_openssl_event(false);

  return EVENT_DONE;
}

int
QUICNetVConnection::connectUp(EThread * /* t ATS_UNUSED */, int /* fd ATS_UNUSED */)
{
  return 0;
}

QUICStreamManager *
QUICNetVConnection::stream_manager()
{
  return this->_stream_manager.get();
}

void
QUICNetVConnection::close_quic_connection(QUICConnectionErrorUPtr error)
{
  if (this->_ssl != nullptr) {
    SSL_SHUTDOWN_EX_ARGS args = {};
    if (error != nullptr) {
      args.quic_error_code = error->code;
      args.quic_reason     = error->msg;
    }
    SSL_shutdown_ex(this->_ssl, SSL_SHUTDOWN_FLAG_NO_BLOCK, &args, sizeof(args));
  }
}

void
QUICNetVConnection::reset_quic_connection()
{
  if (this->_ssl != nullptr) {
    SSL_shutdown_ex(this->_ssl, SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK, nullptr, 0);
  }
}

void
QUICNetVConnection::handle_received_packet(UDPPacket * /* packet ATS_UNUSED */)
{
}

void
QUICNetVConnection::ping()
{
}

QUICConnectionId
QUICNetVConnection::peer_connection_id() const
{
  return QUICConnectionId::ZERO();
}

QUICConnectionId
QUICNetVConnection::original_connection_id() const
{
  return QUICConnectionId::ZERO();
}

QUICConnectionId
QUICNetVConnection::first_connection_id() const
{
  return QUICConnectionId::ZERO();
}

QUICConnectionId
QUICNetVConnection::retry_source_connection_id() const
{
  return QUICConnectionId::ZERO();
}

QUICConnectionId
QUICNetVConnection::initial_source_connection_id() const
{
  return this->_initial_source_connection_id;
}

QUICConnectionId
QUICNetVConnection::connection_id() const
{
  return this->_quic_connection_id;
}

std::string_view
QUICNetVConnection::cids() const
{
  return this->_cid_text;
}

QUICFiveTuple const
QUICNetVConnection::five_tuple() const
{
  return QUICFiveTuple(this->remote_addr, this->local_addr, IPPROTO_UDP);
}

uint32_t
QUICNetVConnection::pmtu() const
{
  return 0;
}

NetVConnectionContext_t
QUICNetVConnection::direction() const
{
  return NET_VCONNECTION_IN;
}

QUICVersion
QUICNetVConnection::negotiated_version() const
{
  return QUIC_SUPPORTED_VERSIONS[0];
}

std::string_view
QUICNetVConnection::negotiated_application_name() const
{
  return this->_negotiated_alpn;
}

void
QUICNetVConnection::on_stream_updated()
{
  this->_schedule_openssl_event(false);
}

bool
QUICNetVConnection::is_closed() const
{
  return this->_openssl_connection_closed();
}

bool
QUICNetVConnection::is_at_anti_amplification_limit() const
{
  return false;
}

bool
QUICNetVConnection::is_address_validation_completed() const
{
  return true;
}

bool
QUICNetVConnection::is_handshake_completed() const
{
  return this->_handshake_completed;
}

void
QUICNetVConnection::net_read_io(NetHandler * /* nh ATS_UNUSED */)
{
  SCOPED_MUTEX_LOCK(lock, this->mutex, this_ethread());
  this->handleEvent(QUIC_EVENT_PACKET_READ_READY, nullptr);
}

int64_t
QUICNetVConnection::load_buffer_and_write(int64_t /* towrite ATS_UNUSED */, MIOBufferAccessor & /* buf ATS_UNUSED */,
                                          int64_t & /* total_written ATS_UNUSED */, int & /* needs ATS_UNUSED */)
{
  return 0;
}

void
QUICNetVConnection::_bindSSLObject()
{
  NetVCAttach(this->_ssl, this);
  TLSBasicSupport::bind(this->_ssl, this);
  TLSEventSupport::bind(this->_ssl, this);
  ALPNSupport::bind(this->_ssl, this);
  TLSSessionResumptionSupport::bind(this->_ssl, this);
  TLSSNISupport::bind(this->_ssl, this);
  TLSCertSwitchSupport::bind(this->_ssl, this);
  QUICSupport::bind(this->_ssl, this);
}

void
QUICNetVConnection::_unbindSSLObject()
{
  NetVCDetach(this->_ssl);
  TLSBasicSupport::unbind(this->_ssl);
  TLSEventSupport::unbind(this->_ssl);
  ALPNSupport::unbind(this->_ssl);
  TLSSessionResumptionSupport::unbind(this->_ssl);
  TLSSNISupport::unbind(this->_ssl);
  TLSCertSwitchSupport::unbind(this->_ssl);
  QUICSupport::unbind(this->_ssl);
}

void
QUICNetVConnection::_schedule_packet_write_ready(bool delay)
{
  this->_schedule_openssl_event(delay);
}

void
QUICNetVConnection::_unschedule_packet_write_ready()
{
  this->_unschedule_openssl_event();
}

void
QUICNetVConnection::_close_packet_write_ready(Event *data)
{
  if (this->_packet_write_ready == data) {
    this->_packet_write_ready = nullptr;
  }
}

void
QUICNetVConnection::_schedule_quiche_timeout()
{
}

void
QUICNetVConnection::_unschedule_quiche_timeout()
{
}

void
QUICNetVConnection::_close_quiche_timeout(Event * /* data ATS_UNUSED */)
{
}

void
QUICNetVConnection::_schedule_closing_event()
{
  QUICConDebug("Scheduling closing event");
  SSL_CONN_CLOSE_INFO info = {};
  if (this->_ssl != nullptr && SSL_get_conn_close_info(this->_ssl, &info, sizeof(info)) == 1) {
    QUICConDebug("QUIC close info: error_code=%" PRIu64 " frame_type=%" PRIu64 " flags=0x%x reason=\"%.*s\"", info.error_code,
                 info.frame_type, info.flags, static_cast<int>(info.reason_len), info.reason == nullptr ? "" : info.reason);
    if (info.error_code == OSSL_QUIC_LOCAL_ERR_IDLE_TIMEOUT) {
      QUICConDebug("QUIC Idle timeout detected");
      this->thread->schedule_imm(this, VC_EVENT_INACTIVITY_TIMEOUT);
      return;
    }
  }

  this->thread->schedule_imm(this, VC_EVENT_EOS);
}

void
QUICNetVConnection::_handle_read_ready()
{
  this->_handle_openssl_events();
}

void
QUICNetVConnection::_handle_write_ready()
{
  this->_handle_openssl_events();
}

void
QUICNetVConnection::_handle_interval()
{
  this->_handle_openssl_events();
}

void
QUICNetVConnection::_handle_openssl_events()
{
  if (this->_ssl == nullptr) {
    return;
  }

  if (SSL_handle_events(this->_ssl) != 1) {
    QUICConDebug("SSL_handle_events failed: %s", ERR_error_string(ERR_peek_error(), nullptr));
  }

  if (this->_stream_manager != nullptr && this->_application_started) {
    this->_accept_openssl_streams();
    this->_process_openssl_streams();
  }

  this->netActivity();
}

void
QUICNetVConnection::_accept_openssl_streams()
{
  while (SSL *stream_ssl = SSL_accept_stream(this->_ssl, SSL_ACCEPT_STREAM_NO_BLOCK)) {
    SSL_set_blocking_mode(stream_ssl, 0);
    SSL_set_event_handling_mode(stream_ssl, SSL_VALUE_EVENT_HANDLING_MODE_IMPLICIT);
    SSL_set_mode(stream_ssl, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);

    QUICStreamId stream_id = SSL_get_stream_id(stream_ssl);
    this->_openssl_streams.emplace(stream_id, stream_ssl);

    if (this->_stream_manager->find_stream(stream_id) == nullptr) {
      [[maybe_unused]] QUICConnectionError err;
      this->_stream_manager->create_stream(stream_id, err);
    }
  }
}

void
QUICNetVConnection::_process_openssl_streams()
{
  std::vector<QUICStreamId> stream_ids;
  stream_ids.reserve(this->_openssl_streams.size());
  std::vector<QUICStreamId> drained_ids;
  size_t                    streams_with_data = 0;
  this->_openssl_send_buffered                = 0;
  for (auto const &[stream_id, stream_ssl] : this->_openssl_streams) {
    if (this->_openssl_draining_streams.count(stream_id) != 0) {
      uint64_t const held = this->_openssl_stream_held(stream_id, stream_ssl);
      if (held == 0) {
        drained_ids.push_back(stream_id);
      }
      this->_openssl_send_buffered += held;
      continue;
    }

    stream_ids.push_back(stream_id);
    if ((SSL_get_stream_type(stream_ssl) & SSL_STREAM_TYPE_WRITE) == 0) {
      continue;
    }
    this->_openssl_send_buffered += this->_openssl_stream_held(stream_id, stream_ssl);

    QUICStream *stream = static_cast<QUICStream *>(this->_stream_manager->find_stream(stream_id));
    if (stream != nullptr && stream->has_data_to_send() && !this->_openssl_stream_write_closed(stream_id, stream_ssl)) {
      ++streams_with_data;
    }
  }

  this->_openssl_streams_with_data = streams_with_data;

  for (QUICStreamId stream_id : drained_ids) {
    if (auto it = this->_openssl_streams.find(stream_id); it != this->_openssl_streams.end()) {
      SSL_free(it->second);
      this->_openssl_streams.erase(it);
    }
    this->_openssl_draining_streams.erase(stream_id);
  }

  // Share one pass's sending among the streams that have data, so that a stream with a large
  // response cannot hold up the others, and each write does not wait behind a long run of
  // writes to other streams.
  size_t const budget       = QUICStream::compute_fair_send_budget(streams_with_data);
  bool         more_to_send = false;

  for (QUICStreamId stream_id : stream_ids) {
    auto stream_it = this->_openssl_streams.find(stream_id);
    if (stream_it == this->_openssl_streams.end()) {
      continue;
    }

    SSL        *stream_ssl = stream_it->second;
    QUICStream *stream     = static_cast<QUICStream *>(this->_stream_manager->find_stream(stream_id));
    if (stream == nullptr) {
      this->_openssl_write_closed_streams.erase(stream_id);
      // The application deletes a stream only once each direction it has is done (the peer's
      // FIN read, ours handed to OpenSSL), and SSL_free does not reset a stream part that was
      // already concluded, so OpenSSL still delivers what it has buffered. Until it has, the
      // SSL object stays so that data counts toward the connection limit; keeping it any longer
      // would make every later pass here walk every stream the connection has ever opened.
      if ((SSL_get_stream_type(stream_ssl) & SSL_STREAM_TYPE_WRITE) != 0 && this->_openssl_stream_held(stream_id, stream_ssl) > 0) {
        this->_openssl_draining_streams.insert(stream_id);
      } else {
        SSL_free(stream_ssl);
        this->_openssl_streams.erase(stream_it);
      }
      continue;
    }

    int stream_type = SSL_get_stream_type(stream_ssl);
    if ((stream_type & SSL_STREAM_TYPE_READ) != 0) {
      stream->receive_data(*this);
    }
    // OpenSSL takes nothing more for a stream whose sending side was reset or whose
    // connection closed, so trying again on every pass would only fail again.
    if (this->_openssl_write_closed_streams.count(stream_id) != 0) {
      continue;
    }
    if ((stream_type & SSL_STREAM_TYPE_WRITE) != 0 || stream->has_data_to_send()) {
      if (static_cast<size_t>(stream->send_data(*this, budget)) >= budget && stream->has_data_to_send()) {
        more_to_send = true;
      }
    }
  }

  // A stream that used its whole budget stopped short of what OpenSSL would take, so run
  // again rather than wait for the next packet or timer.
  if (more_to_send) {
    this->_schedule_packet_write_ready();
  }
}

bool
QUICNetVConnection::_openssl_stream_write_closed(QUICStreamId stream_id, SSL *stream_ssl)
{
  if (this->_openssl_write_closed_streams.count(stream_id) != 0) {
    return true;
  }

  int const state = SSL_get_stream_write_state(stream_ssl);
  if (state != SSL_STREAM_STATE_RESET_LOCAL && state != SSL_STREAM_STATE_RESET_REMOTE && state != SSL_STREAM_STATE_CONN_CLOSED) {
    return false;
  }

  QUICConDebug("stream %" PRIu64 ": cannot write, the sending side is reset or the connection is closed (state %d)", stream_id,
               state);
  this->_openssl_write_closed_streams.insert(stream_id);
  return true;
}

uint64_t
QUICNetVConnection::_openssl_stream_held(QUICStreamId stream_id, SSL *stream_ssl)
{
  uint64_t used = 0;
  if (SSL_get_stream_write_buf_used(stream_ssl, &used) != 1) {
    unsigned long const error = ERR_get_error();
    QUICConDebug("stream %" PRIu64 ": cannot read OpenSSL's send buffer use: %s", stream_id, ERR_error_string(error, nullptr));
    return 0;
  }
  return used;
}

void
QUICNetVConnection::_schedule_openssl_event(bool delay)
{
  if (!delay && this->_packet_write_ready != nullptr) {
    // A pass already due at once is the pass asked for.
    if (this->_openssl_event_immediate) {
      return;
    }
    this->_packet_write_ready->cancel();
    this->_packet_write_ready = nullptr;
  }

  if (this->_packet_write_ready == nullptr && this->thread != nullptr) {
    if (delay) {
      this->_packet_write_ready = this->thread->schedule_in(this, OPENSSL_QUIC_EVENT_INTERVAL);
    } else {
      this->_packet_write_ready = this->thread->schedule_imm(this, QUIC_EVENT_PACKET_WRITE_READY);
    }
    this->_openssl_event_immediate = !delay;
  }
}

void
QUICNetVConnection::wake_for_datagrams()
{
  // Before acceptEvent() has started the connection, its first pass is already on the way.
  if (this->closed == 0 && this->nh != nullptr) {
    this->_schedule_openssl_event(false);
  }
}

void
QUICNetVConnection::_unschedule_openssl_event()
{
  if (this->_packet_write_ready != nullptr) {
    this->_packet_write_ready->cancel();
    this->_packet_write_ready = nullptr;
  }
}

bool
QUICNetVConnection::_openssl_connection_closed() const
{
  if (this->_ssl == nullptr) {
    return true;
  }

  SSL_CONN_CLOSE_INFO info = {};
  return SSL_get_conn_close_info(this->_ssl, &info, sizeof(info)) == 1;
}

int
QUICNetVConnection::populate_protocol(std::string_view *results, int n) const
{
  int retval = 0;
  if (n > retval) {
    results[retval++] = IP_PROTO_TAG_QUIC;
    if (n > retval) {
      results[retval++] = IP_PROTO_TAG_TLS_1_3;
      if (n > retval) {
        retval += super::populate_protocol(results + retval, n - retval);
      }
    }
  }
  return retval;
}

char const *
QUICNetVConnection::protocol_contains(std::string_view prefix) const
{
  char const *retval = nullptr;
  if (prefix.size() <= IP_PROTO_TAG_QUIC.size() && strncmp(IP_PROTO_TAG_QUIC.data(), prefix.data(), prefix.size()) == 0) {
    retval = IP_PROTO_TAG_QUIC.data();
  } else if (prefix.size() <= IP_PROTO_TAG_TLS_1_3.size() &&
             strncmp(IP_PROTO_TAG_TLS_1_3.data(), prefix.data(), prefix.size()) == 0) {
    retval = IP_PROTO_TAG_TLS_1_3.data();
  } else {
    retval = super::protocol_contains(prefix);
  }
  return retval;
}

QUICConnection *
QUICNetVConnection::get_quic_connection()
{
  return static_cast<QUICConnection *>(this);
}

int64_t
QUICNetVConnection::read_stream(QUICStreamId stream_id, uint8_t *buf, size_t len, bool &fin, QUICStreamIO::ErrorCode &error_code)
{
  auto it = this->_openssl_streams.find(stream_id);
  if (it == this->_openssl_streams.end()) {
    error_code = ENOENT;
    return -1;
  }

  SSL_handle_events(it->second);

  size_t read_len = 0;
  fin             = false;
  if (SSL_read_ex(it->second, buf, len, &read_len) == 1) {
    fin = this->stream_read_finished(stream_id);
    return read_len;
  }

  int ssl_error = SSL_get_error(it->second, 0);
  if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
    return 0;
  }
  if (ssl_error == SSL_ERROR_ZERO_RETURN) {
    fin = true;
    return 0;
  }

  error_code = ssl_error;
  return -1;
}

bool
QUICNetVConnection::stream_read_finished(QUICStreamId stream_id)
{
  auto it = this->_openssl_streams.find(stream_id);
  if (it == this->_openssl_streams.end()) {
    return true;
  }

  int state = SSL_get_stream_read_state(it->second);
  return state == SSL_STREAM_STATE_FINISHED || state == SSL_STREAM_STATE_RESET_REMOTE || state == SSL_STREAM_STATE_CONN_CLOSED;
}

int64_t
QUICNetVConnection::stream_write_capacity(QUICStreamId stream_id)
{
  auto it = this->_openssl_streams.find(stream_id);
  if (it == this->_openssl_streams.end()) {
    return -1;
  }

  // OpenSSL starts a stream's send buffer small and grows it only when one write
  // offers more than the buffer has free. The buffer keeps data until the peer
  // acknowledges it, so offering no more than the free room would hold the stream to
  // one initial buffer in flight. Offer room up to the configured limits for the
  // stream and for the connection instead; OpenSSL takes less if the stream's flow
  // control window allows less.
  uint64_t size = 0;
  uint64_t used = 0;
  if (SSL_get_stream_write_buf_size(it->second, &size) != 1 || SSL_get_stream_write_buf_used(it->second, &used) != 1) {
    unsigned long const error = ERR_get_error();
    QUICConDebug("stream %" PRIu64 ": cannot read OpenSSL's send buffer state: %s", stream_id, ERR_error_string(error, nullptr));
    return -1;
  }

  // OpenSSL frees the send buffer once the peer has acknowledged everything up to the
  // FIN, and when the sending side is reset. Either way nothing more can be written. A
  // write can process incoming packets, so the reset may arrive partway through a pass.
  if (size == 0) {
    return this->_openssl_stream_write_closed(stream_id, it->second) ? -1 : 0;
  }

  // Once the connection limit binds, room frees a little at a time as the peer acknowledges
  // data, and every pass offers it to the streams in the same order. Holding each stream with
  // data to an equal share of the limit leaves that room to the streams below their share, so
  // no stream can take it all while another waits.
  uint64_t const share = std::max(this->_max_connection_send_buffer / std::max<uint64_t>(this->_openssl_streams_with_data, 1),
                                  OPENSSL_MIN_STREAM_SEND_SHARE);
  uint64_t const stream_limit    = std::min(this->_max_stream_send_buffer, share);
  uint64_t const stream_room     = used < stream_limit ? stream_limit - used : 0;
  uint64_t const connection_room = this->_openssl_send_buffered < this->_max_connection_send_buffer ?
                                     this->_max_connection_send_buffer - this->_openssl_send_buffered :
                                     0;
  return std::min(stream_room, connection_room);
}

int64_t
QUICNetVConnection::write_stream(QUICStreamId stream_id, uint8_t const *buf, size_t len, bool fin,
                                 QUICStreamIO::ErrorCode &error_code)
{
  auto it = this->_openssl_streams.find(stream_id);
  if (it == this->_openssl_streams.end()) {
    error_code = ENOENT;
    return -1;
  }

  SSL_handle_events(it->second);

  if (len == 0 && fin) {
    SSL_stream_conclude(it->second, 0);
    return 0;
  }

  size_t         written_len = 0;
  const uint64_t flags       = fin ? SSL_WRITE_FLAG_CONCLUDE : 0;
  if (SSL_write_ex2(it->second, buf, len, flags, &written_len) == 1) {
    this->_openssl_send_buffered += written_len;
    if (dbg_ctl_v_quic_net.on()) {
      uint64_t size = 0;
      uint64_t used = 0;
      if (SSL_get_stream_write_buf_size(it->second, &size) == 1 && SSL_get_stream_write_buf_used(it->second, &used) == 1) {
        QUICConVDebug("stream %" PRIu64 ": OpenSSL holds %" PRIu64 " bytes to send or to be acknowledged in a %" PRIu64
                      "-byte buffer, %" PRIu64 " for the connection",
                      stream_id, used, size, this->_openssl_send_buffered);
      } else {
        unsigned long const error = ERR_get_error();
        QUICConVDebug("stream %" PRIu64 ": cannot read OpenSSL's send buffer state: %s", stream_id,
                      ERR_error_string(error, nullptr));
      }
    }
    return written_len;
  }

  int ssl_error = SSL_get_error(it->second, 0);
  if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
    return 0;
  }

  error_code = ssl_error;
  QUICConDebug("Failed to write %zu bytes on QUIC stream %" PRIu64 ": ssl_error=%d, openssl_error=%s", len, stream_id, ssl_error,
               ERR_error_string(ERR_peek_error(), nullptr));
  return -1;
}

void
QUICNetVConnection::reenable(int event)
{
  this->_is_verifying_cert = false;

  if (event == TS_EVENT_ERROR) {
    this->_is_cert_verified = false;
  }

  if (this->get_handshake_hook_state() != SSLHandshakeHookState::HANDSHAKE_HOOKS_CLIENT_HELLO_INVOKE) {
    return;
  }

  if (event == TS_EVENT_ERROR) {
    this->_client_hello_rejected = true;
  }
  this->resume_tls_event();

  // Resume the handshake, whose ClientHello callback runs the remaining hooks. Before acceptEvent() has
  // run, it does this itself.
  if (this->nh != nullptr) {
    this->_schedule_openssl_event(false);
  }
}

int
QUICNetVConnection::run_client_hello_hooks(SSL *ssl)
{
  if (this->_client_hello_rejected) {
    return SSL_CLIENT_HELLO_ERROR;
  }

  TLSSNISupport::ClientHello client_hello{ssl};
  this->on_client_hello(client_hello);
  while (!this->finished_client_hello_hooks()) {
    if (this->get_handshake_hook_state() == SSLHandshakeHookState::HANDSHAKE_HOOKS_CLIENT_HELLO_INVOKE) {
      return SSL_CLIENT_HELLO_RETRY;
    }
    this->callHooks(TS_EVENT_SSL_CLIENT_HELLO);
    if (this->_client_hello_rejected) {
      return SSL_CLIENT_HELLO_ERROR;
    }
  }

  return SSL_CLIENT_HELLO_SUCCESS;
}

Continuation *
QUICNetVConnection::getContinuationForTLSEvents()
{
  return this;
}

EThread *
QUICNetVConnection::getThreadForTLSEvents()
{
  return this->thread;
}

Ptr<ProxyMutex>
QUICNetVConnection::getMutexForTLSEvents()
{
  // The ClientHello hooks can run before acceptEvent() sets nh. This is the NetHandler's mutex.
  return this->mutex;
}

bool
QUICNetVConnection::_isReadyToTransferData() const
{
  return this->_handshake_completed;
}

SSL *
QUICNetVConnection::_get_ssl_object() const
{
  return this->_ssl;
}

ssl_curve_id
QUICNetVConnection::_get_tls_curve() const
{
  if (getIsResumedFromSessionCache()) {
    return getSSLCurveNID();
  } else {
    return SSLGetCurveNID(this->_ssl);
  }
}

std::string_view
QUICNetVConnection::_get_tls_group() const
{
  if (getIsResumedFromSessionCache()) {
    return getSSLGroupName();
  } else {
    return SSLGetGroupName(this->_ssl);
  }
}

std::string
QUICNetVConnection::_get_tls_offered_signature_algorithms() const
{
  return SSLGetOfferedSignatureAlgorithms(this->_ssl);
}

std::string
QUICNetVConnection::_get_tls_negotiated_signature_algorithm() const
{
  return SSLGetNegotiatedSignatureAlgorithm(this->_ssl);
}

int
QUICNetVConnection::_verify_certificate(X509_STORE_CTX * /* ctx ATS_UNUSED */)
{
  TSEvent      eventId;
  TSHttpHookID hookId;
  APIHook     *hook = nullptr;

  if (get_context() == NET_VCONNECTION_IN) {
    eventId = TS_EVENT_SSL_VERIFY_CLIENT;
    hookId  = TS_SSL_VERIFY_CLIENT_HOOK;
  } else {
    eventId = TS_EVENT_SSL_VERIFY_SERVER;
    hookId  = TS_SSL_VERIFY_SERVER_HOOK;
  }
  hook = SSLAPIHooks::instance()->get(TSSslHookInternalID(hookId));
  if (hook != nullptr) {
    this->_is_verifying_cert = true;
    WEAK_SCOPED_MUTEX_LOCK(lock, hook->m_cont->mutex, this_ethread());
    hook->invoke(eventId, this);
  }

  ink_assert(this->_is_verifying_cert == false);
  if (this->_is_cert_verified) {
    return 1;
  }

  return 0;
}

in_port_t
QUICNetVConnection::_get_local_port()
{
  return this->get_local_port();
}

IpEndpoint const &
QUICNetVConnection::_getCertLookupEndpoint()
{
  return this->local_addr;
}

bool
QUICNetVConnection::_isTryingRenegotiation() const
{
  return this->_handshake_completed;
}

shared_SSL_CTX
QUICNetVConnection::_lookupContextByName(std::string const &servername, SSLCertContextType ctxType)
{
  shared_SSL_CTX                ctx = nullptr;
  QUICCertConfig::scoped_config lookup;
  SSLCertContext               *cc = lookup->find(servername, ctxType);

  if (cc && cc->getCtx()) {
    ctx = cc->getCtx();
  }

  return ctx;
}

shared_SSL_CTX
QUICNetVConnection::_lookupContextByIP(SSLCertContextType ctxType)
{
  shared_SSL_CTX                ctx = nullptr;
  QUICCertConfig::scoped_config lookup;
  QUICFiveTuple                 five_tuple = this->five_tuple();
  IpEndpoint                    ip         = five_tuple.destination();
  SSLCertContext               *cc         = lookup->find_for_client(ip, ctxType);

  if (cc && cc->getCtx()) {
    ctx = cc->getCtx();
  }

  return ctx;
}
