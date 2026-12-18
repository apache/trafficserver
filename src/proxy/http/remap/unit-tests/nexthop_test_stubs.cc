/** @file

  nexthop unit test stubs for unit testing nexthop strategies.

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

  @section details Details

  Implements code necessary for Reverse Proxy which mostly consists of
  general purpose hostname substitution in URLs.

 */

#include <memory>

#include "proxy/http/HttpSM.h"
#include "nexthop_test_stubs.h"

int ParentConfig::m_id = 0;

HttpSM::HttpSM() : Continuation(nullptr), vc_table(this) {}
HttpSM::~HttpSM() {}
void
HttpSM::destroy()
{
}
void
HttpSM::handle_api_return()
{
}
void
HttpSM::set_next_state()
{
}

HttpVCTable::HttpVCTable(HttpSM *smp)
{
  sm = smp;
}

void
HttpCacheAction::cancel(Continuation * /* c ATS_UNUSED */)
{
}

int8_t
HttpCacheSM::HttpConfigAccessorImpl::get_read_while_writer() const
{
  return 0;
}

PostDataBuffers::~PostDataBuffers() {}

HttpTunnel::HttpTunnel() {}
HttpTunnelConsumer::HttpTunnelConsumer() {}
HttpTunnelProducer::HttpTunnelProducer() {}
ChunkedHandler::ChunkedHandler() {}

alignas(OverridableHttpConfigParams) char _my_txn_conf[sizeof(OverridableHttpConfigParams)];

// this is done to cleanup and avoid memory leaks in the unit tests.
static HdrHeap *myHeap = nullptr;
void
br_destroy(HttpSM &sm)
{
  HttpRequestData *h = &sm.t_state.request_data;
  if (myHeap != nullptr) {
    myHeap->destroy();
    myHeap = nullptr;
  }
  delete h->hdr;
  delete h->api_info;
}

void
build_request(int64_t sm_id, HttpSM *sm, sockaddr_in *ip, const char *os_hostname, sockaddr const *dest_ip)
{
  sm->sm_id = sm_id;

  if (myHeap == nullptr) {
    myHeap = new_HdrHeap(HdrHeap::DEFAULT_SIZE + 64);
  }
  if (sm->t_state.request_data.hdr != nullptr) {
    delete sm->t_state.request_data.hdr;
  }
  sm->t_state.request_data.hdr = new HTTPHdr();
  sm->t_state.request_data.hdr->create(HTTPType::REQUEST, HTTP_1_1, myHeap);
  sm->t_state.request_data.hostname_str = sm->t_state.arena.str_store(os_hostname, strlen(os_hostname));
  sm->t_state.request_data.xact_start   = time(nullptr);
  ink_zero(sm->t_state.request_data.src_ip);
  ink_zero(sm->t_state.request_data.dest_ip);
  ats_ip_copy(&sm->t_state.request_data.dest_ip.sa, dest_ip);
  sm->t_state.request_data.incoming_port = 80;
  if (sm->t_state.request_data.api_info != nullptr) {
    delete sm->t_state.request_data.api_info;
  }
  sm->t_state.request_data.api_info = new HttpApiInfo();
  if (ip != nullptr) {
    memcpy(&sm->t_state.request_data.src_ip.sin, ip, sizeof(*ip));
  }
  sm->t_state.request_data.xact_start = time(0);

  memset(_my_txn_conf, 0, sizeof(_my_txn_conf));
  OverridableHttpConfigParams *oride = reinterpret_cast<OverridableHttpConfigParams *>(_my_txn_conf);
  oride->parent_retry_time           = 1;
  oride->parent_fail_threshold       = 1;
  sm->t_state.txn_conf               = reinterpret_cast<OverridableHttpConfigParams *>(_my_txn_conf);
}

void
GetConfigInteger(int *v, const char *n)
{
  if (v != nullptr && n != nullptr) {
    if (strcmp(n, "proxy.config.http.parent_proxy.max_trans_retries") == 0) {
      *v = 1;
    } else {
      *v = 0;
    }
  }
}

void
PrintToStdErr(const char *fmt, ...)
{
  va_list args;
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
}

char *
HttpRequestData::get_string()
{
  return nullptr;
}
const char *
HttpRequestData::get_host()
{
  return nullptr;
}
sockaddr const *
HttpRequestData::get_ip()
{
  return nullptr;
}

sockaddr const *
HttpRequestData::get_client_ip()
{
  return &src_ip.sa;
}

#include "api/InkAPIInternal.h"
void
ConfigUpdateCbTable::invoke()
{
}

#include "iocore/utils/Machine.h"

static bool StubMachineInit = []() -> bool {
  Machine::init("localhost", nullptr);
  return true;
}();

#include "proxy/HostStatus.h"

HostStatRec::HostStatRec(){};
HostStatus::HostStatus() {}

HostStatus::~HostStatus()
{
  for (auto i = this->hosts_statuses.begin(); i != this->hosts_statuses.end(); ++i) {
    delete i->second;
  }
}

HostStatRec *
HostStatus::getHostStatus(const std::string_view name)
{
  if (this->hosts_statuses[std::string(name)] == nullptr) {
    // for unit tests only, always return a record with HOST_STATUS_UP, if it wasn't set with setHostStatus
    static HostStatRec rec;
    rec.status = TSHostStatus::TS_HOST_STATUS_UP;
    return &rec;
  }
  return this->hosts_statuses[std::string(name)];
}

void
HostStatus::setHostStatus(const std::string_view host, TSHostStatus status, unsigned int down_time, unsigned int reason)
{
  if (this->hosts_statuses[std::string(host)] == nullptr) {
    this->hosts_statuses[std::string(host)] = new (HostStatRec);
  }
  this->hosts_statuses[std::string(host)]->status          = status;
  this->hosts_statuses[std::string(host)]->reasons         = reason;
  this->hosts_statuses[std::string(host)]->local_down_time = down_time;
  NH_Dbg(DbgCtl{"next_hop"}, "setting host status for '%.*s' to %s", static_cast<int>(host.size()), host.data(),
         host_status_name(status));
}

// Stub implementations for Parent Selection hash utilities
#include "proxy/ParentSelection.h"
#include "tscore/Hash.h"
#include "tscore/HashSip.h"

ParentHashAlgorithm
parseHashAlgorithm(std::string_view name)
{
  if (name == "siphash13") {
    return ParentHashAlgorithm::SIPHASH13;
  } else {
    return ParentHashAlgorithm::SIPHASH24;
  }
}

std::unique_ptr<ATSHash64>
createHashInstance(ParentHashAlgorithm algo, uint64_t seed0, uint64_t seed1)
{
  switch (algo) {
  case ParentHashAlgorithm::SIPHASH24:
    return std::make_unique<ATSHash64Sip24>(seed0, seed1);
  case ParentHashAlgorithm::SIPHASH13:
    return std::make_unique<ATSHash64Sip13>(seed0, seed1);
  default:
    return std::make_unique<ATSHash64Sip24>(seed0, seed1);
  }
}
