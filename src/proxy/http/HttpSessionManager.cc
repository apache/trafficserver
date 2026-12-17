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

/****************************************************************************

   HttpSessionManager.cc

   Description:


 ****************************************************************************/

#include "../../iocore/net/P_UnixNet.h"
#include "../../iocore/net/P_UnixNetVConnection.h"
#include "../../iocore/net/P_SSLClientUtils.h"
#include "proxy/http/HttpSessionManager.h"
#include "proxy/ProxySession.h"
#include "proxy/http/HttpSM.h"
#include "proxy/http/HttpDebugNames.h"
#include "iocore/eventsystem/IOBuffer.h"
#include "iocore/net/TLSSNISupport.h"
#include "ts/ats_probe.h"
#include <algorithm>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
DbgCtl dbg_ctl_http_ss{"http_ss"};

bool
validate_session_origin_cert(HttpSM *sm, PoolableSession *session)
{
  NetVConnection *netvc = session->get_netvc();
  if (origin_presented_raw_public_key(netvc)) {
    // Deliberately not gated on multiplexing, the SNI match mask, the scheme, or NAME being in
    // verify_server_properties: only a pin set can vouch for this origin, and the pool key, a name or
    // an address, does not determine which set that is.
    return ServerSessionPool::validate_pinned_origin(sm, netvc);
  }

  if (!session->is_multiplexing()) {
    return true;
  }
  return validate_server_certificate_hostname(netvc, sm->get_outbound_sni_for_cert_verification());
}

} // end anonymous namespace

// Initialize a thread to handle HTTP session management
void
initialize_thread_for_http_sessions(EThread *thread)
{
  thread->server_session_pool = new ServerSessionPool(thread);
}

HttpSessionManager httpSessionManager;

ServerSessionPool::ServerSessionPool(EThread *thread)
  : Continuation(new_ProxyMutex()), m_ip_pool(1023), m_fqdn_pool(1023), m_thread(thread)
{
  SET_HANDLER(&ServerSessionPool::eventHandler);
  m_ip_pool.set_expansion_policy(IPTable::MANUAL);
  m_fqdn_pool.set_expansion_policy(FQDNTable::MANUAL);
}

void
ServerSessionPool::requestPurge()
{
  ink_assert(m_thread != nullptr);
  // This is called for every request once the connection limit is reached, so only schedule one event.
  if (!m_purge_requested.load(std::memory_order_relaxed) && !m_purge_requested.exchange(true)) {
    m_thread->schedule_imm(this);
  }
}

void
ServerSessionPool::purgeableSessionsOf(EThread *thread, std::vector<PoolableSession *> &sessions)
{
  for (PoolableSession &ssn : m_ip_pool) {
    if (NetVConnection *vc = ssn.get_netvc(); vc != nullptr && vc->thread == thread && !ssn.is_multiplexing()) {
      sessions.push_back(&ssn);
    }
  }
}

void
ServerSessionPool::closeSessions(std::vector<PoolableSession *> const &sessions)
{
  EThread *ethread = this_ethread();

  // With the net handler locked the VCs are freed right away, otherwise that waits for the
  // inactivity cop.
  MUTEX_TRY_LOCK(lock, get_NetHandler(ethread)->mutex, ethread);

  for (PoolableSession *ssn : sessions) {
    ssn->do_io_close();
  }
}

bool
ServerSessionPool::match(PoolableSession *ss, sockaddr const *addr, CryptoHash const &hostname_hash,
                         TSServerSessionSharingMatchMask match_style)
{
  bool retval = match_style != 0;
  if (retval && (TS_SERVER_SESSION_SHARING_MATCH_MASK_IP & match_style)) {
    retval = ats_ip_addr_port_eq(ss->get_remote_addr(), addr);
  }
  if (retval && (TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTONLY & match_style)) {
    retval = (ats_ip_port_cast(addr) == ats_ip_port_cast(ss->get_remote_addr()) && ss->hostname_hash == hostname_hash);
  }
  return retval;
}

bool
ServerSessionPool::validate_host_sni(HttpSM *sm, NetVConnection *netvc)
{
  bool retval = true;
  if (sm->t_state.scheme == URL_WKSIDX_HTTPS) {
    // The sni_servername of the connection was set on HttpSM::do_http_server_open
    // by fetching the hostname from the server request.  So the connection should only
    // be reused if the hostname in the new request is the same as the host name in the
    // original request
    if (auto snis = netvc->get_service<TLSSNISupport>(); snis) {
      const char *session_sni = snis->get_sni_server_name();
      if (session_sni && session_sni[0] != '\0') {
        // TS-4468: If the connection matches, make sure the SNI server
        // name (if present) matches the request hostname
        auto req_host{sm->t_state.hdr_info.server_request.host_get()};
        retval = strlen(session_sni) == req_host.length() && strncasecmp(session_sni, req_host.data(), req_host.length()) == 0;
        Dbg(dbg_ctl_http_ss, "validate_host_sni host=%*.s, sni=%s", static_cast<int>(req_host.length()), req_host.data(),
            session_sni);
      }
    } else {
      retval = false;
    }
  }
  return retval;
}

bool
ServerSessionPool::validate_sni(HttpSM *sm, NetVConnection *netvc)
{
  bool retval = true;
  // Verify that the sni name on this connection would match the sni we would have use to create
  // a new connection.
  //
  if (sm->t_state.scheme == URL_WKSIDX_HTTPS) {
    if (auto snis = netvc->get_service<TLSSNISupport>(); snis) {
      const char      *session_sni  = snis->get_sni_server_name();
      std::string_view proposed_sni = sm->get_outbound_sni();
      Dbg(dbg_ctl_http_ss, "validate_sni proposed_sni=%.*s, sni=%s", static_cast<int>(proposed_sni.length()), proposed_sni.data(),
          session_sni);
      retval = sni_matches(proposed_sni, session_sni);
    } else {
      retval = false;
    }
  }
  return retval;
}

bool
ServerSessionPool::sni_matches(std::string_view proposed_sni, const char *session_sni)
{
  // A plain comparison, because get_sni_server_name() yields "" rather than nullptr when the
  // connection sent no name, and a session that sent none must be reusable by a request whose
  // outbound SNI is empty.
  return proposed_sni == std::string_view{session_sni != nullptr ? session_sni : ""};
}

bool
ServerSessionPool::validate_pinned_origin(HttpSM *sm, NetVConnection *netvc)
{
  // The entry is selected by the request's outbound SNI or, without one, by the address it would
  // connect to. Sessions to different addresses behind one hostname can be pool candidates
  // for each other, and sni.yaml can pin a different set for each.
  char buffer[INET6_ADDRSTRLEN];

  return origin_rpk_pin_matches(netvc,
                                next_hop_property_key(sm->get_outbound_sni(), &sm->t_state.current.server->dst_addr.sa, buffer),
                                sm->get_outbound_verify_server_policy(), sm->t_state.txn_conf->ssl_client_ca_rpk_filename,
                                sm->t_state.txn_conf->ssl_client_ca_cert_path);
}

bool
ServerSessionPool::validate_cert(HttpSM *sm, NetVConnection *netvc)
{
  bool retval = true;
  // Verify that the cert file associated this connection would match the cert file we would have use to create
  // a new connection.
  //
  if (sm->t_state.scheme == URL_WKSIDX_HTTPS) {
    const char      *session_cert  = netvc->options.ssl_client_cert_name;
    std::string_view proposed_cert = sm->get_outbound_cert();
    Dbg(dbg_ctl_http_ss, "validate_cert proposed_cert=%.*s, cert=%s", static_cast<int>(proposed_cert.size()), proposed_cert.data(),
        session_cert);
    if (!session_cert || proposed_cert.length() == 0) {
      retval = session_cert == nullptr && proposed_cert.length() == 0;
    } else {
      retval = proposed_cert.compare(session_cert) == 0;
    }
  }
  return retval;
}

HSMresult_t
ServerSessionPool::acquireSession(sockaddr const *addr, CryptoHash const &hostname_hash,
                                  TSServerSessionSharingMatchMask match_style, HttpSM *sm, PoolableSession *&to_return)
{
  HSMresult_t zret = HSMresult_t::NOT_FOUND;
  to_return        = nullptr;

  if ((TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTONLY & match_style) && !(TS_SERVER_SESSION_SHARING_MATCH_MASK_IP & match_style)) {
    Dbg(dbg_ctl_http_ss, "Search for host name only not IP.  Pool size %zu", m_fqdn_pool.count());
    // This is broken out because only in this case do we check the host hash first. The range must be checked
    // to verify an upstream that matches port and SNI name is selected. Walk backwards to select oldest.
    in_port_t  port  = ats_ip_port_cast(addr);
    auto       range = m_fqdn_pool.equal_range(hostname_hash);
    auto       iter  = std::make_reverse_iterator(range.end());
    auto const end   = std::make_reverse_iterator(range.begin());
    while (iter != end) {
      Dbg(dbg_ctl_http_ss, "Compare port 0x%x against 0x%x", port, ats_ip_port_cast(iter->get_remote_addr()));
      if (port == ats_ip_port_cast(iter->get_remote_addr()) &&
          (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_SNI) || validate_sni(sm, iter->get_netvc())) &&
          (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTSNISYNC) || validate_host_sni(sm, iter->get_netvc())) &&
          (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_CERT) || validate_cert(sm, iter->get_netvc())) &&
          validate_session_origin_cert(sm, &*iter)) {
        zret = HSMresult_t::DONE;
        break;
      }
      ++iter;
    }
    if (zret == HSMresult_t::DONE) {
      to_return = &*iter;
      if (!to_return->is_multiplexing()) {
        this->removeSession(to_return);
      }
    } else if (iter != end) {
      Dbg(dbg_ctl_http_ss, "Failed find entry due to name mismatch %s", sm->t_state.current.server->name);
    }
  } else if (TS_SERVER_SESSION_SHARING_MATCH_MASK_IP & match_style) { // matching is not disabled.
    auto range = m_ip_pool.equal_range(addr);
    // We want to access the sessions in LIFO order, so start from the back of the list.
    auto       iter = std::make_reverse_iterator(range.end());
    auto const end  = std::make_reverse_iterator(range.begin());
    // The range is all that is needed in the match IP case, otherwise need to scan for matching fqdn
    // And matches the other constraints as well
    // Note the port is matched as part of the address key so it doesn't need to be checked again.
    if (match_style & (~TS_SERVER_SESSION_SHARING_MATCH_MASK_IP)) {
      while (iter != end) {
        if ((!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTONLY) || iter->hostname_hash == hostname_hash) &&
            (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_SNI) || validate_sni(sm, iter->get_netvc())) &&
            (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTSNISYNC) || validate_host_sni(sm, iter->get_netvc())) &&
            (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_CERT) || validate_cert(sm, iter->get_netvc())) &&
            validate_session_origin_cert(sm, &*iter)) {
          zret = HSMresult_t::DONE;
          break;
        }
        ++iter;
      }
    } else {
      while (iter != end) {
        if (validate_session_origin_cert(sm, &*iter)) {
          zret = HSMresult_t::DONE;
          break;
        }
        ++iter;
      }
    }
    if (zret == HSMresult_t::DONE) {
      to_return = &*iter;
      if (!to_return->is_multiplexing()) {
        this->removeSession(to_return);
      }
    }
  }
  return zret;
}

bool
ServerSessionPool::releaseSession(PoolableSession *ss)
{
  IOBufferReader *remote_reader = ss->get_remote_reader();
  if (remote_reader->read_avail() > 0) {
    // The caller is responsible for closing when this returns false.
    Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [release session] origin sent unexpected bytes; not pooling", ss->connection_id());
    return false;
  }

  ss->state = PoolableSession::PooledState::KA_POOLED;
  // Now we need to issue a read on the connection to detect
  //  if it closes on us.  We will get called back in the
  //  continuation for this bucket, ensuring we have the lock
  //  to remove the connection from our lists
  //  Actually need to have a buffer here, otherwise the vc is
  //  disabled
  ss->do_io_read(this, INT64_MAX, remote_reader->mbuf);

  // Transfer control of the write side as well
  ss->do_io_write(this, 0, nullptr);

  ss->set_inactivity_timeout(ss->get_netvc()->get_inactivity_timeout());
  ss->cancel_active_timeout();

  // put it in the pools.
  this->addSession(ss);

  Dbg(dbg_ctl_http_ss,
      "[%" PRId64 "] [release session] "
      "session placed into shared pool",
      ss->connection_id());
  return true;
}

//   Called from the NetProcessor to let us know that a
//    connection has closed down
//
int
ServerSessionPool::eventHandler(int event, void *data)
{
  NetVConnection  *net_vc = nullptr;
  PoolableSession *s      = nullptr;

  switch (event) {
  case EVENT_IMMEDIATE:
  case EVENT_INTERVAL:
    // Both requestPurge and deferClose schedule this pool, and an event from either does whatever
    // work is pending. An event finding nothing to do is harmless.
    if (m_purge_requested.exchange(false) && !httpSessionManager.purge_thread_keepalives()) {
      // The purge needs more and the shared pool is busy, try again shortly.
      if (!m_purge_requested.exchange(true)) {
        this_ethread()->schedule_in_local(this, HRTIME_MSECONDS(10));
      }
    }
    this->closeDeferred();
    return 0;

  case VC_EVENT_READ_READY:
  // The server sent us data.  This is unexpected so
  //   close the connection
  /* Fall through */
  case VC_EVENT_EOS:
  case VC_EVENT_ERROR:
  case VC_EVENT_INACTIVITY_TIMEOUT:
  case VC_EVENT_ACTIVE_TIMEOUT:
    net_vc = static_cast<NetVConnection *>((static_cast<VIO *>(data))->vc_server);
    break;

  default:
    ink_release_assert(0);
    return 0;
  }

  sockaddr const *addr  = net_vc->get_remote_addr();
  bool            found = false;

  for (auto spot = m_ip_pool.find(addr); spot != m_ip_pool.end() && spot->_ip_link.equal(addr, spot); ++spot) {
    if ((s = spot)->get_netvc() == net_vc) {
      // if there was a timeout of some kind on a keep alive connection, and
      // keeping the connection alive will not keep us above the # of max connections
      // to the origin and we are below the min number of keep alive connections to this
      // origin, then reset the timeouts on our end and do not close the connection
      if ((event == VC_EVENT_INACTIVITY_TIMEOUT || event == VC_EVENT_ACTIVE_TIMEOUT) &&
          s->state == PoolableSession::PooledState::KA_POOLED && s->conn_track_group) {
        Dbg(dbg_ctl_http_ss, "s->conn_track_group->min_keep_alive_conns : %d", s->conn_track_group->_min_keep_alive_conns);
        bool connection_count_below_min = s->conn_track_group->_count <= s->conn_track_group->_min_keep_alive_conns;

        if (connection_count_below_min) {
          Dbg(dbg_ctl_http_ss,
              "[%" PRId64 "] [session_bucket] session received io notice [%s], "
              "resetting timeout to maintain minimum number of connections",
              s->connection_id(), HttpDebugNames::get_event_name(event));
          s->get_netvc()->set_inactivity_timeout(s->get_netvc()->get_inactivity_timeout());
          found = true;
          break;
        }
      }

      // We've found our server session. Remove it from
      //   our lists and close it down
      Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [session_pool] session %p received io notice [%s]", s->connection_id(), s,
          HttpDebugNames::get_event_name(event));
      ink_assert(s->state == PoolableSession::PooledState::KA_POOLED);
      // Out of the pool! Now!
      this->removeSession(s);
      // Drop connection on this end. The caller holds the pool lock, which the close does not need,
      // so for a shared pool leave the close until the lock is released.
      if (ServerSessionPool *thread_pool = this_ethread()->server_session_pool; thread_pool != nullptr && thread_pool != this) {
        thread_pool->deferClose(s);
      } else {
        s->do_io_close();
      }
      found = true;
      break;
    }
  }

  if (!found) {
    // We failed to find our session.  This can only be the result of a programming flaw. Since we only ever keep
    // UnixNetVConnections and SSLNetVConnections in the session pool, the dynamic cast won't fail.
    UnixNetVConnection *unix_net_vc = dynamic_cast<UnixNetVConnection *>(net_vc);
    if (unix_net_vc) {
      char peer_ip[INET6_ADDRPORTSTRLEN];
      ats_ip_nptop(unix_net_vc->get_remote_addr(), peer_ip, sizeof(peer_ip));

      Warning("Connection leak from http keep-alive system fd=%d closed=%d peer_ip_port=%s", unix_net_vc->get_fd(),
              unix_net_vc->closed.load(), peer_ip);
    }
    ink_assert(0);
  }
  return 0;
}

void
ServerSessionPool::deferClose(PoolableSession *ssn)
{
  // The session is not tracked by a pool anymore, so nothing can be allowed to fire on it before
  // it is closed.
  ssn->do_io_read(nullptr, 0, nullptr);
  ssn->do_io_write(nullptr, 0, nullptr);
  ssn->cancel_inactivity_timeout();
  ssn->cancel_active_timeout();

  if (m_deferred_close.empty()) {
    this_ethread()->schedule_imm_local(this);
  }
  m_deferred_close.push_back(ssn);
}

void
ServerSessionPool::closeDeferred()
{
  // Closing a session can run plugin hooks, so take the list in case that ends up adding to it.
  std::vector<PoolableSession *> sessions;

  sessions.swap(m_deferred_close);
  closeSessions(sessions);
}

void
HttpSessionManager::init()
{
  m_g_pool = new ServerSessionPool;
  eventProcessor.schedule_spawn(&initialize_thread_for_http_sessions, ET_NET);
}

// A session is closed by the thread that owns its connection. That keeps the closes out of the pool
// lock and away from other threads' connections. This thread closes its sessions right away, so
// that a retry of the request that hit the connection limit can find room without waiting on an
// event. The other threads are asked only if this thread could not close enough sessions. If
// another thread holds the shared pool lock, this thread is asked to purge from an event like the
// others.
//
// The purge closes only the sessions over the limit, plus one for the new connection. A purge of
// each idle session makes each origin pay for a new connection at the same time, and those
// connections can fill the limit again.
void
HttpSessionManager::purge_keepalives(int64_t limit)
{
  // The gauge still counts the sessions that a thread claimed but did not close yet.
  int64_t const excess = Metrics::Gauge::load(http_rsb.current_server_connections) - m_purge_claimed.load() - limit + 1;

  if (excess <= 0) {
    return;
  }
  m_purge_limit.store(limit);
  m_purge_budget.store(excess);

  EThread    *ethread     = this_ethread();
  auto const &group       = eventProcessor.thread_group[ET_NET];
  bool const  purged_here = ethread->server_session_pool != nullptr && this->purge_thread_keepalives();

  if (m_purge_budget.load() <= 0) {
    return;
  }
  for (int i = 0; i < group._count; ++i) {
    if (EThread *thread = group._thread[i]; thread != nullptr && thread->server_session_pool != nullptr) {
      if (thread != ethread || !purged_here) {
        thread->server_session_pool->requestPurge();
      }
    }
  }
}

int64_t
HttpSessionManager::claim_purge(int64_t available)
{
  int64_t budget = m_purge_budget.load();

  while (true) {
    // Sessions can close for other reasons after the purge started, so the budget can be more than
    // the purge still needs.
    int64_t const excess =
      Metrics::Gauge::load(http_rsb.current_server_connections) - m_purge_claimed.load() - m_purge_limit.load() + 1;
    int64_t const claim = std::min({available, budget, excess});

    if (claim <= 0) {
      if (excess <= 0) {
        // The purge is complete, so the threads that wait for the shared pool can stop.
        m_purge_budget.compare_exchange_strong(budget, 0);
      }
      return 0;
    }
    // The claim is counted before it leaves the budget, so a new purge always sees one of the two.
    m_purge_claimed.fetch_add(claim);
    if (m_purge_budget.compare_exchange_weak(budget, budget - claim)) {
      return claim;
    }
    m_purge_claimed.fetch_sub(claim);
  }
}

bool
HttpSessionManager::purge_thread_keepalives()
{
  EThread                       *ethread = this_ethread();
  ServerSessionPool             *pool    = ethread->server_session_pool;
  std::vector<PoolableSession *> sessions;
  bool                           shared_examined = false;

  ink_assert(pool != nullptr);
  if (m_purge_budget.load() <= 0) {
    return true;
  }

  {
    SCOPED_MUTEX_LOCK(lock, pool->mutex, ethread);
    MUTEX_TRY_LOCK(shared_lock, m_g_pool->mutex, ethread);
    size_t shared_first = 0;

    pool->purgeableSessionsOf(ethread, sessions);
    shared_first = sessions.size();
    if (shared_lock.is_locked()) {
      m_g_pool->purgeableSessionsOf(ethread, sessions);
      shared_examined = true;
    }

    // Each session keeps the pool that has it, because the sort mixes the two pools.
    std::vector<std::pair<PoolableSession *, ServerSessionPool *>> candidates;

    candidates.reserve(sessions.size());
    for (size_t i = 0; i < sessions.size(); ++i) {
      candidates.emplace_back(sessions[i], i < shared_first ? pool : m_g_pool);
    }

    size_t const claim = static_cast<size_t>(this->claim_purge(static_cast<int64_t>(candidates.size())));

    // Only the claimed sessions need their order, which keeps the time with the locks short.
    std::partial_sort(candidates.begin(), candidates.begin() + claim, candidates.end(),
                      [](auto const &lhs, auto const &rhs) { return lhs.first->pooled_time < rhs.first->pooled_time; });

    sessions.clear();
    for (size_t i = 0; i < claim; ++i) {
      candidates[i].second->removeSession(candidates[i].first);
      sessions.push_back(candidates[i].first);
    }
  }

  Dbg(dbg_ctl_http_ss, "[purge keepalives] closing %zu sessions owned by this thread", sessions.size());
  ServerSessionPool::closeSessions(sessions);
  m_purge_claimed.fetch_sub(static_cast<int64_t>(sessions.size()));
  return shared_examined || m_purge_budget.load() <= 0;
}

HSMresult_t
HttpSessionManager::acquire_session(HttpSM *sm, sockaddr const *ip, const char *hostname, ProxyTransaction *ua_txn)
{
  PoolableSession                *to_return = nullptr;
  TSServerSessionSharingMatchMask match_style =
    static_cast<TSServerSessionSharingMatchMask>(sm->t_state.txn_conf->server_session_sharing_match);
  CryptoHash  hostname_hash;
  HSMresult_t retval = HSMresult_t::NOT_FOUND;

  CryptoContext().hash_immediate(hostname_hash, (unsigned char *)hostname, strlen(hostname));

  // First check to see if there is a server session bound
  //   to the user agent session
  to_return = ua_txn->get_server_session();
  if (to_return != nullptr) {
    ua_txn->attach_server_session(nullptr);

    // Since the client session is reusing the same server session, it seems that the SNI should match
    // Will the client make requests to different hosts over the same SSL session? Though checking
    // the IP/hostname here seems a bit redundant too
    //
    if (ServerSessionPool::match(to_return, ip, hostname_hash, match_style) &&
        (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_SNI) ||
         ServerSessionPool::validate_sni(sm, to_return->get_netvc())) &&
        (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_HOSTSNISYNC) ||
         ServerSessionPool::validate_host_sni(sm, to_return->get_netvc())) &&
        (!(match_style & TS_SERVER_SESSION_SHARING_MATCH_MASK_CERT) ||
         ServerSessionPool::validate_cert(sm, to_return->get_netvc())) &&
        validate_session_origin_cert(sm, to_return)) {
      Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [acquire session] returning attached session ", to_return->connection_id());
      to_return->state = PoolableSession::PooledState::SSN_IN_USE;
      sm->create_server_txn(to_return);
      return HSMresult_t::DONE;
    }
    // Release this session back to the main session pool and
    //   then continue looking for one from the shared pool
    Dbg(dbg_ctl_http_ss,
        "[%" PRId64 "] [acquire session] "
        "session not a match, returning to shared pool",
        to_return->connection_id());
    to_return->release(nullptr);
    to_return = nullptr;
  }

  // Always check the thread-local pool first. Multiplexing server sessions
  // (HTTP/2) cannot be safely shared across threads -- their state is
  // owned by the EThread that drives their connection -- so they are filed
  // exclusively in the per-thread pool by `Http2ServerSession::add_session`.
  // If the configured pool type is `global`
  // or `global_locked`, only the global pool would otherwise be consulted,
  // which means an existing H/2 origin connection on this thread is invisible
  // to the lookup. Each new request would then open a fresh TCP+TLS+H/2
  // handshake to the origin, defeating multiplexing entirely. Trying the
  // thread-local pool first restores within-thread H/2 origin reuse without
  // changing behavior for HTTP/1.x sessions, which fall through to the
  // configured pool below on a thread-local miss or failed allocation.
  // Multiplexing sessions remain in the thread pool even when allocation fails.
  retval = _acquire_session(ip, hostname_hash, sm, match_style, TS_SERVER_SESSION_SHARING_POOL_THREAD);

  bool const thread_retry = retval == HSMresult_t::RETRY;
  if (retval != HSMresult_t::DONE) {
    if (TS_SERVER_SESSION_SHARING_POOL_GLOBAL == this->get_pool_type() ||
        TS_SERVER_SESSION_SHARING_POOL_HYBRID == this->get_pool_type()) {
      retval = _acquire_session(ip, hostname_hash, sm, match_style, TS_SERVER_SESSION_SHARING_POOL_GLOBAL);
    } else if (TS_SERVER_SESSION_SHARING_POOL_GLOBAL_LOCKED == this->get_pool_type()) {
      retval = _acquire_session(ip, hostname_hash, sm, match_style, TS_SERVER_SESSION_SHARING_POOL_GLOBAL_LOCKED);
    }
  }

  if (thread_retry && this->get_pool_type() != TS_SERVER_SESSION_SHARING_POOL_THREAD) {
    // The caller accounts for the global probe's result independently.
    Metrics::Counter::increment(http_rsb.origin_reuse_fail);
  }
  return retval;
}

namespace
{

// Scoped lock of the session pool based on pool type
// (global_locked vs everything else)
inline bool
lockSessionPool(Ptr<ProxyMutex> &mutex, EThread *const ethread, TSServerSessionSharingPoolType const pool_type,
                MutexLock *const mlock, MutexTryLock *const tlock)
{
  bool locked = false;
  if (TS_SERVER_SESSION_SHARING_POOL_GLOBAL_LOCKED == pool_type) {
    SCOPED_MUTEX_LOCK(lock, mutex, ethread);
    *mlock = std::move(lock);
    locked = true;
  } else {
    MUTEX_TRY_LOCK(lock, mutex, ethread);
    *tlock = std::move(lock);
    locked = tlock->is_locked();
  }
  return locked;
}

} // namespace

HSMresult_t
HttpSessionManager::_acquire_session(sockaddr const *ip, CryptoHash const &hostname_hash, HttpSM *sm,
                                     TSServerSessionSharingMatchMask match_style, TSServerSessionSharingPoolType pool_type)
{
  PoolableSession                                  *to_return = nullptr;
  HSMresult_t                                       retval    = HSMresult_t::NOT_FOUND;
  EThread                                          *ethread   = this_ethread();
  std::optional<UnixNetVConnection::MigrationState> migration;
  bool                                              migration_failed = false;

  // Only the pool search and the hand off of the session's VC need the pool
  // mutex. A pooled VC uses the pool mutex for its VIOs, so holding it keeps
  // the VC's thread from processing the VC. Once the session is out of the
  // pool and its VC is closed or owned by this thread nothing else can reach
  // either of them.
  {
    // Now check to see if we have a connection in our shared connection pool
    Ptr<ProxyMutex> pool_mutex =
      (TS_SERVER_SESSION_SHARING_POOL_THREAD == pool_type) ? ethread->server_session_pool->mutex : m_g_pool->mutex;

    MutexLock    mlock;
    MutexTryLock tlock;

    if (!lockSessionPool(pool_mutex, ethread, pool_type, &mlock, &tlock)) {
      return HSMresult_t::RETRY;
    }

    if (TS_SERVER_SESSION_SHARING_POOL_THREAD == pool_type) {
      retval = ethread->server_session_pool->acquireSession(ip, hostname_hash, match_style, sm, to_return);
      Dbg(dbg_ctl_http_ss, "[acquire session] thread pool search %s", to_return ? "successful" : "failed");
    } else {
      retval = m_g_pool->acquireSession(ip, hostname_hash, match_style, sm, to_return);
      Dbg(dbg_ctl_http_ss, "[acquire session] global pool search %s", to_return ? "successful" : "failed");
      // At this point to_return has been removed from the pool. Do we need to move it
      // to the same thread?
      if (to_return) {
        if (auto *server_vc = dynamic_cast<UnixNetVConnection *>(to_return->get_netvc()); server_vc != nullptr) {
          // Disable i/o on this vc now, but, hold onto the g_pool cont
          // and the mutex to stop any stray events from getting in
          server_vc->do_io_read(m_g_pool, 0, nullptr);
          server_vc->do_io_write(m_g_pool, 0, nullptr);
          if (server_vc->get_thread() == ethread) {
            // Keep things from timing out on us
            server_vc->set_inactivity_timeout(server_vc->get_inactivity_timeout());
          } else {
            // The original VC must be marked closed while the pool mutex is held, its
            // thread depends on the closed flag being stable under the VIO mutex.
            Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [acquire session] migrating session from another thread",
                to_return->connection_id());
            if (!server_vc->detachForMigration(migration.emplace())) {
              migration.reset();
              migration_failed = true;
            }
          }
        }
      }
    }
  }

  if (to_return && (migration || migration_failed)) {
    UnixNetVConnection *new_vc = migration ? UnixNetVConnection::attachMigrated(*migration, sm, ethread) : nullptr;

    // The original VC was closed by the detach and may already be freed.
    to_return->set_netvc(new_vc);
    if (!new_vc) {
      // Close out to_return, we weren't able to get a connection
      Metrics::Counter::increment(http_rsb.origin_shutdown_migration_failure);
      to_return->do_io_close();
      to_return = nullptr;
      retval    = HSMresult_t::NOT_FOUND;
    }
  }

  if (to_return) {
    if (sm->create_server_txn(to_return)) {
      Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [acquire session] return session from shared pool", to_return->connection_id());
      ATS_PROBE2(http_ss_acquire_session, to_return->connection_id(), to_return->get_netvc()->get_socket());
      to_return->state = PoolableSession::PooledState::SSN_IN_USE;
      retval           = HSMresult_t::DONE;
    } else {
      Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [acquire session] failed to get transaction on session from shared pool",
          to_return->connection_id());
      ATS_PROBE2(http_ss_acquire_session_failed, to_return->connection_id(), to_return->get_netvc()->get_socket());
      // Don't close the H2 origin.  Otherwise you get use-after free with the activity timeout cop
      if (!to_return->is_multiplexing()) {
        to_return->do_io_close();
      }
      retval = HSMresult_t::RETRY;
    }
  }

  return retval;
}

HSMresult_t
HttpSessionManager::release_session(PoolableSession *to_release)
{
  EThread           *ethread = this_ethread();
  ServerSessionPool *pool =
    TS_SERVER_SESSION_SHARING_POOL_THREAD == to_release->sharing_pool ? ethread->server_session_pool : m_g_pool;
  bool released_p = true;
  bool pooled     = true;

  // The per thread lock looks like it should not be needed but if it's not locked the close checking I/O op will crash.

  {
    MutexLock    mlock;
    MutexTryLock tlock;
    bool const   locked = lockSessionPool(pool->mutex, ethread, this->get_pool_type(), &mlock, &tlock);

    if (locked) {
      pooled = pool->releaseSession(to_release);
      ATS_PROBE3(http_ss_release_session_global, to_release->connection_id(), to_release->get_netvc()->get_socket(), pooled);
    } else if (this->get_pool_type() == TS_SERVER_SESSION_SHARING_POOL_HYBRID) {
      // Try again with the thread pool
      to_release->sharing_pool = TS_SERVER_SESSION_SHARING_POOL_THREAD;
      ATS_PROBE2(http_ss_release_session_thread, to_release->connection_id(), to_release->get_netvc()->get_socket());
      return release_session(to_release);
    } else {
      Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [release session] could not release session due to lock contention",
          to_release->connection_id());
      ATS_PROBE2(http_ss_release_lock_contended, to_release->connection_id(), to_release->get_netvc()->get_socket());
      released_p = false;
    }
  }

  // A session that was not pooled was never visible to the pool, so it does not need the pool lock to close.
  if (!pooled) {
    // close & free session
    to_release->do_io_close();
  }

  return released_p ? HSMresult_t::DONE : HSMresult_t::RETRY;
}

void
ServerSessionPool::removeSession(PoolableSession *to_remove)
{
  EThread *ethread = this_ethread();
  SCOPED_MUTEX_LOCK(lock, mutex, ethread);
  char peer_ip[INET6_ADDRPORTSTRLEN];
  if (dbg_ctl_http_ss.on()) {
    ats_ip_nptop(to_remove->get_remote_addr(), peer_ip, sizeof(peer_ip));
    Dbg(dbg_ctl_http_ss, "Remove session %p %s m_fqdn_pool size=%zu m_ip_pool_size=%zu", to_remove, peer_ip, m_fqdn_pool.count(),
        m_ip_pool.count());
  }
  m_fqdn_pool.erase(to_remove);
  m_ip_pool.erase(to_remove);
  if (dbg_ctl_http_ss.on()) {
    Dbg(dbg_ctl_http_ss, "After Remove session %p m_fqdn_pool size=%zu m_ip_pool_size=%zu", to_remove, m_fqdn_pool.count(),
        m_ip_pool.count());
  }

  Metrics::Gauge::decrement(http_rsb.pooled_server_connections);
}

void
ServerSessionPool::addSession(PoolableSession *ss)
{
  EThread *ethread = this_ethread();
  SCOPED_MUTEX_LOCK(lock, mutex, ethread);
  // put it in the pools.
  ss->pooled_time = ink_get_hrtime();
  m_ip_pool.insert(ss);
  m_fqdn_pool.insert(ss);

  if (dbg_ctl_http_ss.on()) {
    char peer_ip[INET6_ADDRPORTSTRLEN];
    ats_ip_nptop(ss->get_remote_addr(), peer_ip, sizeof(peer_ip));
    Dbg(dbg_ctl_http_ss, "[%" PRId64 "] [add session] session placed into shared pool under ip %s", ss->connection_id(), peer_ip);
  }

  Metrics::Gauge::increment(http_rsb.pooled_server_connections);
}
