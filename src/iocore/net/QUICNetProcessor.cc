/** @file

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

#include "P_Net.h"
#include "P_QUICNet.h"
#include "P_QUICNetProcessor.h"
#include "P_QUICPacketHandler.h"
#include "P_QUICNetVConnection.h"
#include "P_UDPNet.h"
#include "P_UnixNet.h"
#include "P_UnixUDPConnection.h"
#include "iocore/eventsystem/UnixSocket.h"
#include "iocore/net/PollCont.h"
#include "iocore/net/UDPNet.h"
#include "iocore/net/quic/QUICGlobals.h"
#include "iocore/net/quic/QUICTypes.h"
#include "iocore/net/quic/QUICConfig.h"
#include "iocore/net/QUICMultiCertConfigLoader.h"
//
// Global Data
//

QUICNetProcessor quic_NetProcessor;

namespace
{
DbgCtl dbg_ctl_vv_quiche{"vv_quiche"};
DbgCtl dbg_ctl_quic_ps{"quic_ps"};
DbgCtl dbg_ctl_udpnet{"udpnet"};
DbgCtl dbg_ctl_iocore_net_processor{"iocore_net_processor"};

} // end anonymous namespace

static void
debug_log(const char *line, void * /* argp ATS_UNUSED */)
{
  Dbg(dbg_ctl_vv_quiche, "%s\n", line);
}

QUICNetProcessor::QUICNetProcessor() {}

QUICNetProcessor::~QUICNetProcessor()
{
  if (this->_quiche_config != nullptr) {
    quiche_config_free(this->_quiche_config);
  }
}

void
QUICNetProcessor::init()
{
  // first we allocate a QUICPollCont.
  this->quicPollCont_offset = eventProcessor.allocate(sizeof(QUICPollCont));

  // schedule event
  eventProcessor.schedule_spawn(&initialize_thread_for_quic_net, ET_NET);
}

int
QUICNetProcessor::start(int, size_t /* stacksize ATS_UNUSED */)
{
  QUIC::init();
  // This initialization order matters ...
  // QUICInitializeLibrary();
  QUICConfig::startup();
  QUICCertConfig::startup();
  QUICConfig::scoped_config params;

  // tag_on() only checks the tag pattern, not whether debug output is globally
  // enabled -- use on() so a tag that happens to match "vv_quiche" as a substring
  // (e.g. "vv_quic") doesn't permanently install quiche's trace-level Rust logger
  // regardless of proxy.config.diags.debug.enabled.
  if (dbg_ctl_vv_quiche.on()) {
    quiche_enable_debug_logging(debug_log, NULL);
  }
  this->_quiche_config = quiche_config_new(QUICHE_PROTOCOL_VERSION);

  std::string quic_app_protos = "\02h3\x05h3-29\x05h3-27";
  if (!params->disable_http_0_9()) {
    quic_app_protos = "\02h3\x05h3-29\x05hq-29\x05h3-27\x05hq-27\0";
  }
  quiche_config_set_application_protos(this->_quiche_config,
                                       const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(quic_app_protos.c_str())),
                                       quic_app_protos.size());

  quiche_config_set_max_idle_timeout(this->_quiche_config, params->no_activity_timeout_in());
  quiche_config_set_max_recv_udp_payload_size(this->_quiche_config, params->get_max_recv_udp_payload_size_in());
  quiche_config_set_max_send_udp_payload_size(this->_quiche_config, params->get_max_send_udp_payload_size_in());
  quiche_config_set_initial_max_data(this->_quiche_config, params->initial_max_data_in());
  quiche_config_set_initial_max_stream_data_bidi_local(this->_quiche_config, params->initial_max_stream_data_bidi_local_in());
  quiche_config_set_initial_max_stream_data_bidi_remote(this->_quiche_config, params->initial_max_stream_data_bidi_remote_in());
  quiche_config_set_initial_max_stream_data_uni(this->_quiche_config, params->initial_max_stream_data_uni_in());
  quiche_config_set_initial_max_streams_bidi(this->_quiche_config, params->initial_max_streams_bidi_in());
  quiche_config_set_initial_max_streams_uni(this->_quiche_config, params->initial_max_streams_uni_in());
  quiche_config_set_disable_active_migration(this->_quiche_config, params->disable_active_migration());
  quiche_config_set_active_connection_id_limit(this->_quiche_config, params->active_cid_limit_in());
  quiche_config_set_cc_algorithm(this->_quiche_config, params->get_cc_algorithm());

#ifdef TLS1_3_VERSION_DRAFT_TXT
  // FIXME: remove this when TLS1_3_VERSION_DRAFT_TXT is removed
  Dbg(dbg_ctl_quic_ps, "%s", TLS1_3_VERSION_DRAFT_TXT);
#endif

  return 0;
}

NetAccept *
QUICNetProcessor::createNetAccept(const NetProcessor::AcceptOptions &opt)
{
  if (this->_ctable == nullptr) {
    QUICConfig::scoped_config params;
    this->_ctable = new QUICConnectionTable(params->connection_table_size());
  }
  return new QUICPacketHandlerIn(opt, *this->_ctable, *this->_quiche_config);
}

NetVConnection *
QUICNetProcessor::allocate_vc(EThread *t)
{
  QUICNetVConnection *vc;

  if (t) {
    vc = THREAD_ALLOC(quicNetVCAllocator, t);
    new (vc) QUICNetVConnection();
  } else {
    if (likely(vc = quicNetVCAllocator.alloc())) {
      new (vc) QUICNetVConnection();
      vc->from_accept_thread = true;
    }
  }
  vc->ep.syscall = false;
  return vc;
}

Action *
QUICNetProcessor::connect_re(Continuation *cont, sockaddr const *remote_addr, NetVCOptions const &opt)
{
  Dbg(dbg_ctl_quic_ps, "connect to server");
  EThread *t = cont->mutex->thread_holding;
  ink_assert(t);

  int     fd;
  Action *status;
  bool    result = udpNet.CreateUDPSocket(&fd, remote_addr, &status, opt);
  if (!result) {
    cont->handleEvent(NET_EVENT_OPEN_FAILED, reinterpret_cast<void *>(-static_cast<intptr_t>(errno ? errno : EIO)));
    return ACTION_IO_ERROR;
  }

  QUICNetVConnection *vc = static_cast<QUICNetVConnection *>(this->allocate_vc(t));

  vc->options = opt;

  // Setup UDPConnection
  UnixUDPConnection *con = new UnixUDPConnection(fd);
  Dbg(dbg_ctl_quic_ps, "con=%p fd=%d", con, fd);

  QUICPacketHandlerOut *packet_handler = new QUICPacketHandlerOut();
  if (opt.local_ip.isValid()) {
    con->setBinding(opt.local_ip, opt.local_port);
  }
  con->bindToThread(packet_handler, t);

  PollCont       *pc = get_UDPPollCont(con->ethread);
  PollDescriptor *pd = pc->pollDescriptor;

  errno   = 0;
  int res = con->ep.start(pd, con, get_UDPNetHandler(cont->getThreadAffinity()), EVENTIO_READ);
  if (res < 0) {
    Dbg(dbg_ctl_udpnet, "Error: %s (%d)", strerror(errno), errno);
  }

  // Setup QUICNetVConnection
  QUICConnectionId client_dst_cid = QUICConnectionId::random();
  // vc->init set handler of vc `QUICNetVConnection::startEvent`
  vc->init(QUIC_SUPPORTED_VERSIONS[0], client_dst_cid, client_dst_cid, con, packet_handler);
  packet_handler->init(vc);

  // Connection ID will be changed
  vc->id = net_next_connection_number();
  vc->set_context(NET_VCONNECTION_OUT);
  vc->con.setRemote(remote_addr);
  vc->submit_time = ink_get_hrtime();
  vc->mutex       = cont->mutex;
  vc->action_     = cont;

  if (t->is_event_type(opt.etype)) {
    MUTEX_TRY_LOCK(lock, cont->mutex, t);
    if (lock.is_locked()) {
      MUTEX_TRY_LOCK(lock2, get_NetHandler(t)->mutex, t);
      if (lock2.is_locked()) {
        vc->connectUp(t, NO_FD);
        return ACTION_RESULT_DONE;
      }
    }
  }

  // Try to stay on the current thread if it is the right type
  if (t->is_event_type(opt.etype)) {
    t->schedule_imm(vc);
  } else { // Otherwise, pass along to another thread of the right type
    eventProcessor.schedule_imm(vc, opt.etype);
  }

  return ACTION_RESULT_DONE;
}

Action *
QUICNetProcessor::main_accept(Continuation *cont, SOCKET fd, AcceptOptions const &opt)
{
  // UnixNetProcessor *this_unp = static_cast<UnixNetProcessor *>(this);
  Dbg(dbg_ctl_iocore_net_processor, "NetProcessor::main_accept - port %d,recv_bufsize %d, send_bufsize %d, sockopt 0x%0x",
      opt.local_port, opt.recv_bufsize, opt.send_bufsize, opt.sockopt_flags);

  int        accept_threads = opt.accept_threads; // might be changed.
  IpEndpoint accept_ip;                           // local binding address.
  // char thr_name[MAX_THREAD_NAME_LENGTH];

  NetAccept *na = createNetAccept(opt);

  if (accept_threads < 0) {
    accept_threads = RecGetRecordInt("proxy.config.accept_threads").value_or(0);
  }
  Metrics::Gauge::increment(net_rsb.accepts_currently_open);

  if (opt.localhost_only) {
    accept_ip.setToLoopback(opt.ip_family);
  } else if (opt.local_ip.isValid()) {
    accept_ip.assign(opt.local_ip);
  } else {
    accept_ip.setToAnyAddr(opt.ip_family);
  }
  ink_assert(0 < opt.local_port && opt.local_port < 65536);
  accept_ip.network_order_port() = htons(opt.local_port);

  na->server.sock = UnixSocket{fd};
  ats_ip_copy(&na->server.accept_addr, &accept_ip);

  na->action_ = new NetAcceptAction(cont, &na->server);
  na->init_accept();

  return na->action_.get();
}
