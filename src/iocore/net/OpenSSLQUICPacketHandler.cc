/** @file

  OpenSSL native QUIC listener support.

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

#include "P_QUICPacketHandler.h"
#include "P_QUICNetProcessor.h"
#include "P_QUICNetVConnection.h"
#include "P_SSLCertLookup.h"
#include "P_UnixNet.h"
#include "iocore/net/QUICMultiCertConfigLoader.h"
#include "iocore/net/quic/QUICConfig.h"
#include "tscore/ink_atomic.h"
#include "tscore/ink_sock.h"

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cerrno>
#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <string>
#include <vector>

namespace
{
constexpr ink_hrtime OPENSSL_QUIC_EVENT_INTERVAL = HRTIME_MSECONDS(2);
// How long a listener waits for a service that neither the poll nor its timer runs: to go on draining its socket after
// MAX_TICKS_PER_SERVICE, or to wake the connections whose datagrams a connection's pass read. An event scheduled for
// now by a handler runs before the thread goes on to its timers and its poll, so a listener and its connections could
// keep scheduling each other and neither would get a turn; a delayed one waits for the next turn of the event loop.
constexpr ink_hrtime OPENSSL_QUIC_FOLLOWUP_DELAY = HRTIME_MSECONDS(1);
// The most OpenSSL ticks one listener service makes for the datagrams it drains. A tick reads at most one datagram
// because peer_capture_bio_recvmmsg() takes one per read, and services every connection of the listener, so this bounds
// the time one service holds the thread; it is the number of datagrams OpenSSL asks for in one read.
constexpr int MAX_TICKS_PER_SERVICE = 32;

DbgCtl dbg_ctl_openssl_quic{"openssl_quic"};

struct PeerCaptureBioState {
  BIO                 *inner{nullptr};
  IpEndpoint           last_peer;
  bool                 have_last_peer{false};
  QUICPacketHandlerIn *listener{nullptr}; ///< The listener whose socket this reads, told of every datagram read.
};

thread_local PeerCaptureBioState *active_peer_capture = nullptr;

void
free_quic_peer_ex_data(void *, void *ptr, CRYPTO_EX_DATA *, int, long, void *)
{
  delete static_cast<IpEndpoint *>(ptr);
}

int
quic_peer_ex_data_index()
{
  static int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, free_quic_peer_ex_data);

  return index;
}

bool
bio_addr_to_ip_endpoint(IpEndpoint &endpoint, BIO_ADDR const *bio_addr)
{
  if (bio_addr == nullptr) {
    return false;
  }

  in_port_t const port = BIO_ADDR_rawport(bio_addr);
  if (BIO_ADDR_family(bio_addr) == AF_INET) {
    in_addr_t addr = 0;
    size_t    len  = sizeof(addr);

    if (BIO_ADDR_rawaddress(bio_addr, &addr, &len) != 1 || len != sizeof(addr)) {
      return false;
    }

    ats_ip4_set(&endpoint, addr, port);
    return true;
  }

  if (BIO_ADDR_family(bio_addr) == AF_INET6) {
    in6_addr addr;
    size_t   len = sizeof(addr);

    if (BIO_ADDR_rawaddress(bio_addr, &addr, &len) != 1 || len != sizeof(addr)) {
      return false;
    }

    ats_ip6_set(&endpoint, addr, port);
    return true;
  }

  return false;
}

PeerCaptureBioState *
peer_capture_state(BIO *bio)
{
  return static_cast<PeerCaptureBioState *>(BIO_get_data(bio));
}

BIO_MSG *
bio_msg_at(BIO_MSG *msg, size_t stride, size_t index)
{
  return reinterpret_cast<BIO_MSG *>(reinterpret_cast<char *>(msg) + (stride * index));
}

void
update_last_peer(PeerCaptureBioState &state, BIO_MSG const &msg)
{
  IpEndpoint peer;
  bool const known = msg.peer != nullptr && bio_addr_to_ip_endpoint(peer, msg.peer);
  if (known) {
    state.last_peer      = peer;
    state.have_last_peer = true;
    active_peer_capture  = &state;
  }
  if (state.listener != nullptr) {
    state.listener->datagram_read(known ? &peer : nullptr);
  }
}

void
copy_retry_flags(BIO *bio, BIO *inner)
{
  BIO_clear_retry_flags(bio);
  BIO_set_flags(bio, BIO_get_retry_flags(inner));
  BIO_set_retry_reason(bio, BIO_get_retry_reason(inner));
}

int
peer_capture_bio_create(BIO *bio)
{
  BIO_set_init(bio, 0);
  BIO_set_data(bio, nullptr);
  BIO_set_shutdown(bio, 1);

  return 1;
}

int
peer_capture_bio_destroy(BIO *bio)
{
  if (bio == nullptr) {
    return 0;
  }

  auto *state = peer_capture_state(bio);
  if (state != nullptr) {
    if (active_peer_capture == state) {
      active_peer_capture = nullptr;
    }
    BIO_free(state->inner);
    delete state;
    BIO_set_data(bio, nullptr);
  }
  BIO_set_init(bio, 0);

  return 1;
}

int
peer_capture_bio_write(BIO *bio, char const *data, int len)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  int const result = BIO_write(state->inner, data, len);
  copy_retry_flags(bio, state->inner);

  return result;
}

int
peer_capture_bio_write_ex(BIO *bio, char const *data, size_t len, size_t *written)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  int const result = BIO_write_ex(state->inner, data, len, written);
  copy_retry_flags(bio, state->inner);

  return result;
}

int
peer_capture_bio_sendmmsg(BIO *bio, BIO_MSG *msg, size_t stride, size_t num_msg, uint64_t flags, size_t *num_processed)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  int const result = BIO_sendmmsg(state->inner, msg, stride, num_msg, flags, num_processed);
  copy_retry_flags(bio, state->inner);

  return result;
}

int
peer_capture_bio_read(BIO *bio, char *data, int len)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  int const result = BIO_read(state->inner, data, len);
  copy_retry_flags(bio, state->inner);

  return result;
}

int
peer_capture_bio_read_ex(BIO *bio, char *data, size_t len, size_t *read_bytes)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  int const result = BIO_read_ex(state->inner, data, len, read_bytes);
  copy_retry_flags(bio, state->inner);

  return result;
}

int
peer_capture_bio_recvmmsg(BIO *bio, BIO_MSG *msg, size_t stride, size_t num_msg, uint64_t flags, size_t *num_processed)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  size_t const read_limit = std::min<size_t>(num_msg, 1);

  int const result = BIO_recvmmsg(state->inner, msg, stride, read_limit, flags, num_processed);
  copy_retry_flags(bio, state->inner);

  if (result == 1 && num_processed != nullptr && *num_processed > 0) {
    update_last_peer(*state, *bio_msg_at(msg, stride, 0));
  }

  return result;
}

long
peer_capture_bio_ctrl(BIO *bio, int cmd, long larg, void *parg)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  return BIO_ctrl(state->inner, cmd, larg, parg);
}

long
peer_capture_bio_callback_ctrl(BIO *bio, int cmd, BIO_info_cb *cb)
{
  auto *state = peer_capture_state(bio);
  if (state == nullptr || state->inner == nullptr) {
    return 0;
  }

  return BIO_callback_ctrl(state->inner, cmd, cb);
}

BIO_METHOD *
peer_capture_bio_method()
{
  static BIO_METHOD *method = []() -> BIO_METHOD * {
    BIO_METHOD *m = BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(), "ATS OpenSSL QUIC peer capture");
    if (m == nullptr) {
      return nullptr;
    }

    BIO_meth_set_create(m, peer_capture_bio_create);
    BIO_meth_set_destroy(m, peer_capture_bio_destroy);
    BIO_meth_set_write(m, peer_capture_bio_write);
    BIO_meth_set_write_ex(m, peer_capture_bio_write_ex);
    BIO_meth_set_sendmmsg(m, peer_capture_bio_sendmmsg);
    BIO_meth_set_read(m, peer_capture_bio_read);
    BIO_meth_set_read_ex(m, peer_capture_bio_read_ex);
    BIO_meth_set_recvmmsg(m, peer_capture_bio_recvmmsg);
    BIO_meth_set_ctrl(m, peer_capture_bio_ctrl);
    BIO_meth_set_callback_ctrl(m, peer_capture_bio_callback_ctrl);

    return m;
  }();

  return method;
}

BIO *
new_peer_capture_bio(int fd, QUICPacketHandlerIn *listener)
{
  BIO *inner = BIO_new_dgram(fd, BIO_NOCLOSE);
  if (inner == nullptr) {
    return nullptr;
  }

  BIO *bio = BIO_new(peer_capture_bio_method());
  if (bio == nullptr) {
    BIO_free(inner);
    return nullptr;
  }

  auto *state     = new PeerCaptureBioState;
  state->inner    = inner;
  state->listener = listener;
  BIO_set_data(bio, state);
  BIO_set_init(bio, 1);

  return bio;
}

int
new_pending_quic_connection_cb(SSL_CTX *, SSL *new_ssl, void *)
{
  auto *capture = active_peer_capture;
  if (capture == nullptr || !capture->have_last_peer) {
    return 1;
  }

  int const index = quic_peer_ex_data_index();
  if (index < 0) {
    return 0;
  }

  delete static_cast<IpEndpoint *>(SSL_get_ex_data(new_ssl, index));
  auto *peer = new IpEndpoint(capture->last_peer);
  if (SSL_set_ex_data(new_ssl, index, peer) != 1) {
    delete peer;
    return 0;
  }

  return 1;
}

bool
get_bio_peer_addr(BIO *bio, IpEndpoint &remote_addr)
{
  if (bio == nullptr) {
    return false;
  }

  BIO_ADDR *peer_addr = BIO_ADDR_new();
  if (peer_addr == nullptr) {
    return false;
  }

  bool const success = BIO_dgram_get_peer(bio, peer_addr) == 1 && bio_addr_to_ip_endpoint(remote_addr, peer_addr);
  BIO_ADDR_free(peer_addr);

  return success;
}

bool
get_quic_peer_addr(SSL *ssl, IpEndpoint &remote_addr)
{
  int const index = quic_peer_ex_data_index();
  if (index >= 0) {
    auto *peer = static_cast<IpEndpoint *>(SSL_get_ex_data(ssl, index));
    if (peer != nullptr) {
      remote_addr = *peer;
      return true;
    }
  }

  return get_bio_peer_addr(SSL_get_rbio(ssl), remote_addr) || get_bio_peer_addr(SSL_get_wbio(ssl), remote_addr);
}

} // end anonymous namespace

QUICPacketHandler::QUICPacketHandler()
{
  this->_closed_con_collector        = std::make_unique<QUICClosedConCollector>();
  this->_closed_con_collector->mutex = new_ProxyMutex();
}

QUICPacketHandler::~QUICPacketHandler()
{
  if (this->_collector_event != nullptr) {
    this->_collector_event->cancel();
    this->_collector_event = nullptr;
  }
}

void
QUICPacketHandler::close_connection(QUICNetVConnection *conn)
{
  this->_peers.remove(conn);

  int isin = ink_atomic_swap(&conn->in_closed_queue, 1);
  if (!isin) {
    this->_closed_con_collector->closedQueue.push(conn);
  }
}

void
QUICPacketHandler::send_packet(UDPConnection * /* udp_con ATS_UNUSED */, IpEndpoint & /* addr ATS_UNUSED */,
                               Ptr<IOBufferBlock> /* udp_payload ATS_UNUSED */, uint16_t /* segment_size ATS_UNUSED */,
                               struct timespec * /* send_at_hint ATS_UNUSED */)
{
}

QUICPacketHandlerIn::QUICPacketHandlerIn(NetProcessor::AcceptOptions const &opt) : NetAccept(opt), QUICPacketHandler()
{
  this->mutex = new_ProxyMutex();
}

QUICPacketHandlerIn::~QUICPacketHandlerIn()
{
  if (this->_polled) {
    this->ep.stop();
  }
  if (this->_event != nullptr) {
    this->_event->cancel();
    this->_event = nullptr;
  }
  if (this->_followup != nullptr) {
    this->_followup->cancel();
    this->_followup = nullptr;
  }
  if (this->_listener != nullptr) {
    SSL_free(this->_listener);
    this->_listener = nullptr;
  }
}

NetProcessor *
QUICPacketHandlerIn::getNetProcessor() const
{
  return &quic_NetProcessor;
}

NetAccept *
QUICPacketHandlerIn::clone() const
{
  auto *a = new QUICPacketHandlerIn(this->opt);
  ats_ip_copy(&a->server.accept_addr, &this->server.accept_addr);
  a->action_ = this->action_;
  return a;
}

int
QUICPacketHandlerIn::acceptEvent(int /* event ATS_UNUSED */, void *data)
{
  this->setThreadAffinity(this_ethread());

  if (this->_collector_event == nullptr) {
    this->_collector_event = this_ethread()->schedule_every(this->_closed_con_collector.get(), HRTIME_MSECONDS(100));
  }

  if (this->_listener == nullptr && this->_start_listener() != Listen::started) {
    this->_stop_unstarted_listener();
    return EVENT_DONE;
  }

  // Besides the timer, the poll and _followup run this listener, and each keeps its own event: forgetting the timer's
  // event here when another one runs would start a second timer next to it.
  if (data == this->_event) {
    this->_event = nullptr;
  }
  if (data == this->_followup) {
    this->_followup = nullptr;
  }

  this->_start_polling();
  this->_service_listener();
  this->_schedule_event();

  return EVENT_CONT;
}

void
QUICPacketHandlerIn::init_accept(EThread *t)
{
  if (t == nullptr) {
    t = eventProcessor.assign_thread(ET_NET);
  }

  // A lone acceptor hands every connection to the session acceptor on this one thread, so the session
  // acceptor can borrow the thread's mutex.
  if (!this->action_->continuation->mutex) {
    this->action_->continuation->mutex = t->mutex;
    this->action_->mutex               = t->mutex;
  }

  this->_schedule_on(t);
}

void
QUICPacketHandlerIn::init_accept_per_thread_listeners()
{
#if defined(__linux__) || defined(SO_REUSEPORT_LB)
  auto const         &net_threads = eventProcessor.thread_group[ET_NET];
  ip_port_text_buffer addr;
  ats_ip_nptop(&this->server.accept_addr, addr, sizeof(addr));

  // Every socket is bound before any acceptor runs. The kernel picks a socket for a datagram by hashing
  // over however many sockets are bound at that moment, so a connection established while the group
  // was still growing could have its later datagrams sent to a listener that does not know it.
  std::vector<QUICPacketHandlerIn *> acceptors;
  for (int i = 0; i < net_threads._count; ++i) {
    auto        *a      = (i == 0) ? this : static_cast<QUICPacketHandlerIn *>(this->clone());
    Listen const result = a->_start_listener(i);
    if (result == Listen::started) {
      acceptors.push_back(a);
      continue;
    }

    if (a != this) {
      a->server.close();
      delete a;
    } else if (result == Listen::port_not_shared) {
      Warning("HTTP/3 port %d: one OpenSSL QUIC listener serves %s, because its socket cannot share the port", this->opt.local_port,
              addr);
      this->server.close();
      this->init_accept(nullptr);
      return;
    }
    break;
  }

  if (acceptors.empty()) {
    this->_stop_unstarted_listener();
    return;
  }
  if (acceptors.size() < static_cast<size_t>(net_threads._count)) {
    Warning("HTTP/3 port %d: the OpenSSL QUIC listener for net thread %zu on %s failed to start (see the error above), so only "
            "%zu of %d net threads accept HTTP/3 connections on this port",
            this->opt.local_port, acceptors.size(), addr, acceptors.size(), net_threads._count);
  }
  Dbg(dbg_ctl_openssl_quic, "accepting OpenSSL QUIC connections on %zu of %d net threads", acceptors.size(), net_threads._count);

  // Continuation::handleEvent() requires the caller to hold the continuation's mutex, and each net thread
  // holds its own for good, so a session acceptor called from every net thread cannot have one. As with
  // TCP per-thread accept, its mutex stays unset: the QUIC session acceptors hold only state fixed at
  // startup, and the IP-allow configuration they read is a reference-counted snapshot.
  for (size_t i = 0; i < acceptors.size(); ++i) {
    acceptors[i]->_schedule_on(net_threads._thread[i]);
  }
#else
  // Without SO_REUSEPORT load balancing, one of the sockets would receive every datagram.
  Note("HTTP/3 port %d: one OpenSSL QUIC listener serves the port, because this platform does not spread a shared port "
       "over its sockets",
       this->opt.local_port);
  this->init_accept(nullptr);
#endif
}

void
QUICPacketHandlerIn::_stop_unstarted_listener()
{
  ip_port_text_buffer addr;
  Error("HTTP/3 port %d: no OpenSSL QUIC listener started on %s", this->opt.local_port,
        ats_ip_nptop(&this->server.accept_addr, addr, sizeof(addr)));
  this->server.close();
  SSL_free(this->_listener);
  this->_listener = nullptr;
}

void
QUICPacketHandlerIn::_schedule_on(EThread *t)
{
  SET_HANDLER(&QUICPacketHandlerIn::acceptEvent);
  this->mutex = get_NetHandler(t)->mutex;
  t->schedule_imm(this);
}

Continuation *
QUICPacketHandlerIn::_get_continuation()
{
  return this;
}

void
QUICPacketHandlerIn::_recv_packet(int /* event ATS_UNUSED */, UDPPacket * /* udpPacket ATS_UNUSED */)
{
}

QUICPacketHandlerIn::Listen
QUICPacketHandlerIn::_start_listener(int net_thread)
{
  ip_port_text_buffer addr;
  std::string         where{ats_ip_nptop(&this->server.accept_addr, addr, sizeof(addr))};
  if (net_thread >= 0) {
    where += " for net thread " + std::to_string(net_thread);
  }

  if (!this->server.sock.is_ok()) {
    this->server.sock = UnixSocket{this->server.accept_addr.sa.sa_family, SOCK_DGRAM, 0};
    if (!this->server.sock.is_ok()) {
      Error("failed to create OpenSSL QUIC UDP socket on %s: %s", where.c_str(), strerror(errno));
      return Listen::failed;
    }

    if (this->server.accept_addr.sa.sa_family == AF_INET6 && this->server.sock.enable_option(IPPROTO_IPV6, IPV6_V6ONLY) < 0) {
      Error("failed to set IPV6_V6ONLY on OpenSSL QUIC socket on %s: %s", where.c_str(), strerror(errno));
      return Listen::failed;
    }
    if (net_thread >= 0) {
      if (this->server.sock.enable_option(SOL_SOCKET, SO_REUSEPORT) < 0) {
        Warning("failed to set SO_REUSEPORT on OpenSSL QUIC socket on %s: %s", where.c_str(), strerror(errno));
        return Listen::port_not_shared;
      }
#ifdef SO_REUSEPORT_LB
      // Where it exists, SO_REUSEPORT alone does not spread datagrams over the group.
      if (this->server.sock.enable_option(SOL_SOCKET, SO_REUSEPORT_LB) < 0) {
        Warning("failed to set SO_REUSEPORT_LB on OpenSSL QUIC socket on %s: %s", where.c_str(), strerror(errno));
        return Listen::port_not_shared;
      }
#endif
    }
    if (this->server.sock.enable_option(SOL_SOCKET, SO_REUSEADDR) < 0) {
      Error("failed to set SO_REUSEADDR on OpenSSL QUIC socket on %s: %s", where.c_str(), strerror(errno));
      return Listen::failed;
    }
    if (this->server.sock.bind(&this->server.accept_addr.sa, ats_ip_size(&this->server.accept_addr.sa)) < 0) {
      Error("failed to bind OpenSSL QUIC socket on %s: %s", where.c_str(), strerror(errno));
      return Listen::failed;
    }
  }

  if (this->server.sock.set_nonblocking() < 0) {
    Error("failed to make OpenSSL QUIC socket on %s nonblocking: %s", where.c_str(), strerror(errno));
    return Listen::failed;
  }
  if (this->opt.recv_bufsize > 0) {
    this->server.sock.set_rcvbuf_size(this->opt.recv_bufsize);
  }
  if (this->opt.send_bufsize > 0) {
    this->server.sock.set_sndbuf_size(this->opt.send_bufsize);
  }

  QUICCertConfig::scoped_config server_cert;
  QUICConfig::scoped_config     params;
  auto                          default_ctx    = server_cert->defaultContext();
  uint64_t                      listener_flags = 0;
  if (!params->stateless_retry()) {
    listener_flags |= SSL_LISTENER_FLAG_NO_VALIDATE;
  }

  SSL_CTX_set_new_pending_conn_cb(default_ctx.get(), new_pending_quic_connection_cb, nullptr);

  this->_listener = SSL_new_listener(default_ctx.get(), listener_flags);
  if (this->_listener == nullptr) {
    Error("failed to create OpenSSL QUIC listener on %s", where.c_str());
    return Listen::failed;
  }

  BIO *bio = new_peer_capture_bio(this->server.sock.get_fd(), this);
  if (bio == nullptr) {
    Error("failed to create OpenSSL QUIC peer capture BIO on %s", where.c_str());
    return Listen::failed;
  }
  SSL_set_bio(this->_listener, bio, bio);
  if (SSL_get_rbio(this->_listener) == nullptr || SSL_get_wbio(this->_listener) == nullptr) {
    Error("failed to configure OpenSSL QUIC listener socket on %s", where.c_str());
    return Listen::failed;
  }
  SSL_set_blocking_mode(this->_listener, 0);
  SSL_set_event_handling_mode(this->_listener, SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT);

  SSL_set_feature_request_uint(this->_listener, SSL_VALUE_QUIC_IDLE_TIMEOUT, params->no_activity_timeout_in());
  SSL_set_feature_request_uint(this->_listener, SSL_VALUE_QUIC_STREAM_BIDI_LOCAL_AVAIL, params->initial_max_streams_bidi_in());
  SSL_set_feature_request_uint(this->_listener, SSL_VALUE_QUIC_STREAM_UNI_LOCAL_AVAIL, params->initial_max_streams_uni_in());
  SSL_set_incoming_stream_policy(this->_listener, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);

  if (SSL_listen(this->_listener) != 1) {
    Error("failed to start OpenSSL QUIC listener on %s", where.c_str());
    return Listen::failed;
  }

  Dbg(dbg_ctl_openssl_quic, "OpenSSL QUIC listener started on %s, fd %d", where.c_str(), this->server.sock.get_fd());
  return Listen::started;
}

void
QUICPacketHandlerIn::_service_listener()
{
  this->_in_service = true;

  // The poll reports a socket only when datagrams arrive, so a service that leaves some in the socket would not run
  // again for them until more arrive or the timer fires. A tick reads one datagram, so tick until a tick reads none.
  // A tick can also read none while more are waiting, when a read fails for a reason other than an empty socket; the
  // 2 ms timer is then the only thing that runs the listener again for them.
  bool drained = false;
  for (int tick = 0; tick < MAX_TICKS_PER_SERVICE && !drained; ++tick) {
    uint64_t const read_before = this->_datagrams_read;
    SSL_handle_events(this->_listener);
    drained = this->_datagrams_read == read_before;
  }

  while (SSL *ssl = SSL_accept_connection(this->_listener, SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
    SSL_set_blocking_mode(ssl, 0);
    SSL_set_event_handling_mode(ssl, SSL_VALUE_EVENT_HANDLING_MODE_IMPLICIT);
    SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
    SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE);

    auto *vc = static_cast<QUICNetVConnection *>(getNetProcessor()->allocate_vc(this_ethread()));
    if (vc == nullptr) {
      SSL_free(ssl);
      continue;
    }

    IpEndpoint remote_addr;
    bool const peer_known = get_quic_peer_addr(ssl, remote_addr);
    if (!peer_known) {
      remote_addr.setToAnyAddr(this->server.accept_addr.sa.sa_family);
    }

    vc->id = net_next_connection_number();
    vc->set_quic_endpoints(this->server.accept_addr, remote_addr);
    vc->submit_time = ink_get_hrtime();
    vc->thread      = this_ethread();
    vc->mutex       = get_NetHandler(this_ethread())->mutex;
    vc->action_     = this->action_->continuation;
    vc->set_is_transparent(this->opt.f_inbound_transparent);
    vc->set_context(NET_VCONNECTION_IN);
    vc->options.ip_proto  = NetVCOptions::USE_UDP;
    vc->options.ip_family = this->server.accept_addr.sa.sa_family;
    // init() binds the NetVC to the SSL object, after which OpenSSL can run the ClientHello hooks on it, so
    // set the NetVC up first.
    vc->init(ssl, this);
    // Without its peer, a connection is not woken by its datagrams and runs from its own timer.
    if (peer_known) {
      this->_peers.add(remote_addr, vc);
    }
    this_ethread()->schedule_imm(vc, EVENT_NONE, nullptr);
  }

  this->_in_service = false;

  // Datagrams read in the ticks above, by the accept loop, or by connection passes since the last service.
  this->_peers.take_woken(this->_woken);
  for (QUICPeerWakeTable::Member member : this->_woken) {
    static_cast<QUICNetVConnection *>(member)->wake_for_datagrams();
  }

  // Stopped at the cap with datagrams left.
  if (!drained) {
    this->_schedule_followup();
  }
}

void
QUICPacketHandlerIn::datagram_read(IpEndpoint const *peer)
{
  ++this->_datagrams_read;
  if (peer != nullptr) {
    this->_peers.record(*peer);
  }
  // A connection's pass read it, so no service of this listener is running to wake its connection.
  if (!this->_in_service) {
    this->_schedule_followup();
  }
}

void
QUICPacketHandlerIn::_start_polling()
{
  if (this->_poll_started) {
    return;
  }
  this->_poll_started = true;

  if (this->ep.start(get_PollDescriptor(this_ethread()), this, EVENTIO_READ) < 0) {
    int const           err = errno;
    ip_port_text_buffer addr;
    Warning("OpenSSL QUIC listener on %s is not polled, so it runs every %" PRId64 " ms only: %s",
            ats_ip_nptop(&this->server.accept_addr, addr, sizeof(addr)), ink_hrtime_to_msec(OPENSSL_QUIC_EVENT_INTERVAL),
            strerror(err));
    return;
  }
  this->_polled = true;
}

void
QUICPacketHandlerIn::_schedule_followup()
{
  if (this->_followup == nullptr) {
    this->_followup = this_ethread()->schedule_in(this, OPENSSL_QUIC_FOLLOWUP_DELAY);
  }
}

void
QUICPacketHandlerIn::_schedule_event()
{
  if (this->_event == nullptr) {
    this->_event = this_ethread()->schedule_in(this, OPENSSL_QUIC_EVENT_INTERVAL);
  }
}

void
QUICPacketHandlerOut::init(QUICNetVConnection * /* vc ATS_UNUSED */)
{
}

Continuation *
QUICPacketHandlerOut::_get_continuation()
{
  return this;
}

void
QUICPacketHandlerOut::_recv_packet(int /* event ATS_UNUSED */, UDPPacket * /* udp_packet ATS_UNUSED */)
{
}
