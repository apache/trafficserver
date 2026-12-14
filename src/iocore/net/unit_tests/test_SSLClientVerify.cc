/** @file

  Catch based unit tests for origin certificate verification, exercised
  through the public inknet boundary, sslNetProcessor.connect_re(), against
  an in-process TLS server.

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

#include "iocore/net/Net.h"
#include "iocore/net/NetProcessor.h"
#include "iocore/net/NetVConnection.h"
#include "iocore/net/NetVCOptions.h"
#include "iocore/net/YamlSNIConfig.h"

#include "TLSTestServer.h"

#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>
#include <iocore/eventsystem/EventSystem.h>

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
}

#include <chrono>
#include <future>
#include <ostream>
#include <string_view>
#include <utility>

namespace
{
using namespace std::chrono_literals;

using inknet_test::TLSTestServer;

// 127.0.0.1, the address the test server listens on.
constexpr std::string_view loopback_v4{"\x7f\x00\x00\x01", 4};

// 127.0.0.2, an address the test server does not listen on.
constexpr std::string_view other_loopback_v4{"\x7f\x00\x00\x02", 4};

// ::ffff:127.0.0.1, the 16-octet IPv4-mapped form of 127.0.0.1.
constexpr std::string_view loopback_v4_mapped{"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\x7f\x00\x00\x01", 16};

// For a certificate without a subjectAltName.
constexpr std::string_view no_ip_san{};

// An active rather than an inactivity timeout, because the handshake replaces the connection's inactivity timeout
// with the configured handshake timeout.
constexpr auto handshake_active_timeout = 5s;

// Bounds the whole attempt on the client's event thread, including a connect that never answers. When it expires the
// client cancels the connect or closes the connection there.
constexpr auto connect_deadline = 10s;
static_assert(handshake_active_timeout < connect_deadline);

// The test stops waiting for a result only if the client's event thread fails to report within its own deadline.
constexpr auto result_wait_timeout = 15s;
static_assert(connect_deadline < result_wait_timeout);

// The client's timeout comes before the server's, so that a stalled handshake is reported as a timeout and not as the
// rejection that the server's disconnect would look like.
static_assert(handshake_active_timeout < inknet_test::server_wait_timeout);

enum class ConnectResult { handshake_completed, handshake_failed, timed_out };

std::ostream &operator<<(std::ostream &os, ConnectResult result);

// Connects without SNI, checking only the server's name, and acting on a mismatch according to policy.
ConnectResult connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy);

// The mapped address keeps v4's port.
swoc::IPEndpoint make_ipv4_mapped(sockaddr const *v4);

// Whether an IPv6 socket can connect to an IPv4-mapped address here. Some hosts disable IPv6 or mapped addresses, and
// there a mapped-destination case would fail on the connect before verification is reached.
bool can_connect_ipv4_mapped();

// Connects with sslNetProcessor.connect_re() from an ET_NET thread and reports whether the TLS handshake completed.
// Once connect() starts it, the client owns itself and is reclaimed on its event thread before it reports.
class ConnectClient : public Continuation
{
public:
  NetVCOptions opts;

  ConnectClient(sockaddr const *dest);

  // The client must not be used after this returns.
  ConnectResult connect();

private:
  int start(int event, void *data);
  int handle(int event, void *data);
  int reclaim(int event, void *data);

  // The handshake needs both directions: the write sends the ClientHello and the read receives the reply.
  // The write completes only after the handshake succeeds.
  void start_handshake(NetVConnection *vc);

  void        finish(ConnectResult result);
  void        release_connection();
  static void free_buffer(MIOBuffer *&buf);

  IpEndpoint                  _dest;
  Event                      *_deadline        = nullptr;
  Action                     *_pending_connect = nullptr;
  bool                        _connect_answered{false};
  NetVConnection             *_vc        = nullptr;
  MIOBuffer                  *_write_buf = nullptr;
  MIOBuffer                  *_read_buf  = nullptr;
  bool                        _reported{false};
  ConnectResult               _result{ConnectResult::timed_out};
  std::promise<ConnectResult> _done;
};
} // namespace

// Each rejection case has a permissive twin with the same certificate and destination. The twin's handshake completes,
// so the enforced rejection does not come from a TLS setup that cannot complete a handshake. The enforced control
// accepts a self-signed certificate whose name matches, so the rejection does not come from chain trust either.

TEST_CASE("Name verification without SNI completes the handshake for a common name matching the destination address")
{
  TLSTestServer server{"127.0.0.1", no_ip_san};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI completes the handshake for an IP SAN matching the destination address")
{
  TLSTestServer server{"unrelated.example", loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI completes the handshake for an IPv4 IP SAN matching an IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI rejects an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.wait_for_handshake_attempt());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI rejects an IPv4-mapped IPv6 IP SAN for an IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.wait_for_handshake_attempt());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IPv4-mapped IPv6 IP SAN for an "
          "IPv4-mapped IPv6 destination")
{
  if (!can_connect_ipv4_mapped()) {
    SKIP("IPv4-mapped IPv6 connections are unavailable");
  }
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

namespace
{
ConnectResult
connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy)
{
  auto *client                        = new ConnectClient(destination);
  client->opts.verifyServerPolicy     = policy;
  client->opts.verifyServerProperties = YamlSNIConfig::Property::NAME_MASK;
  return client->connect();
}

ConnectClient::ConnectClient(sockaddr const *dest) : Continuation(new_ProxyMutex())
{
  _dest.assign(dest);
  SET_HANDLER(&ConnectClient::start);
}

ConnectResult
ConnectClient::connect()
{
  auto result = _done.get_future();
  eventProcessor.schedule_imm(this, ET_NET);
  if (result.wait_for(result_wait_timeout) != std::future_status::ready) {
    return ConnectResult::timed_out;
  }
  return result.get();
}

int
ConnectClient::start(int /* event */, void * /* data */)
{
  SET_HANDLER(&ConnectClient::handle);
  _deadline = this_ethread()->schedule_in(this, HRTIME_SECONDS(connect_deadline.count()));

  Action *connecting = sslNetProcessor.connect_re(this, &_dest.sa, opts);
  if (connecting == nullptr) {
    finish(ConnectResult::handshake_failed);
  } else if (connecting != ACTION_RESULT_DONE && !_connect_answered) {
    _pending_connect = connecting;
  }
  return EVENT_DONE;
}

int
ConnectClient::handle(int event, void *data)
{
  switch (event) {
  case EVENT_INTERVAL:
    _deadline = nullptr;
    finish(ConnectResult::timed_out);
    break;
  case NET_EVENT_OPEN:
    _connect_answered = true;
    _pending_connect  = nullptr;
    start_handshake(static_cast<NetVConnection *>(data));
    break;
  case NET_EVENT_OPEN_FAILED:
    _connect_answered = true;
    _pending_connect  = nullptr;
    finish(ConnectResult::handshake_failed);
    break;
  case VC_EVENT_READ_READY:
  case VC_EVENT_WRITE_READY:
    break;
  case VC_EVENT_WRITE_COMPLETE:
    finish(ConnectResult::handshake_completed);
    break;
  // A stalled handshake is not a rejection, so a test expecting one does not pass on a hang.
  case VC_EVENT_INACTIVITY_TIMEOUT:
  case VC_EVENT_ACTIVE_TIMEOUT:
    finish(ConnectResult::timed_out);
    break;
  default:
    finish(ConnectResult::handshake_failed);
    break;
  }
  return EVENT_CONT;
}

void
ConnectClient::start_handshake(NetVConnection *vc)
{
  _vc = vc;
  _vc->set_active_timeout(HRTIME_SECONDS(handshake_active_timeout.count()));
  _read_buf = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  _vc->do_io_read(this, INT64_MAX, _read_buf);
  _write_buf = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  _write_buf->write("x", 1);
  _vc->do_io_write(this, 1, _write_buf->alloc_reader());
}

void
ConnectClient::finish(ConnectResult result)
{
  if (_reported) {
    return;
  }
  _reported = true;
  if (_deadline != nullptr) {
    _deadline->cancel();
    _deadline = nullptr;
  }
  if (_pending_connect != nullptr) {
    _pending_connect->cancel();
    _pending_connect = nullptr;
  }
  release_connection();
  _result = result;

  // Deleted from a later event, after the callback that reported has unwound.
  SET_HANDLER(&ConnectClient::reclaim);
  this_ethread()->schedule_imm(this);
}

int
ConnectClient::reclaim(int /* event */, void * /* data */)
{
  // The result is published only after the client is deleted, so a test that has its result has nothing left
  // pending on the network thread when the test run shuts that thread down.
  auto done   = std::move(_done);
  auto result = _result;

  delete this;
  done.set_value(result);
  return EVENT_DONE;
}

void
ConnectClient::release_connection()
{
  if (_vc != nullptr) {
    _vc->do_io_close();
    _vc = nullptr;
  }
  free_buffer(_write_buf);
  free_buffer(_read_buf);
}

void
ConnectClient::free_buffer(MIOBuffer *&buf)
{
  if (buf != nullptr) {
    free_MIOBuffer(buf);
    buf = nullptr;
  }
}

swoc::IPEndpoint
make_ipv4_mapped(sockaddr const *v4)
{
  swoc::IPSrv const srv{v4};

  return swoc::IPEndpoint{
    swoc::IPSrv{swoc::IP6Addr{srv.addr().ip4()}, srv.host_order_port()}
  };
}

bool
can_connect_ipv4_mapped()
{
  ats_scoped_fd listener{socket(AF_INET, SOCK_STREAM, 0)};
  if (!listener.isValid()) {
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len        = sizeof(addr);
  if (bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(listener, 1) != 0 ||
      getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
    return false;
  }

  swoc::IPEndpoint const mapped = make_ipv4_mapped(reinterpret_cast<sockaddr const *>(&addr));
  ats_scoped_fd          client{socket(AF_INET6, SOCK_STREAM, 0)};

  return client.isValid() && connect(client, &mapped.sa, sizeof(sockaddr_in6)) == 0;
}

std::ostream &
operator<<(std::ostream &os, ConnectResult result)
{
  switch (result) {
  case ConnectResult::handshake_completed:
    return os << "handshake_completed";
  case ConnectResult::handshake_failed:
    return os << "handshake_failed";
  case ConnectResult::timed_out:
    return os << "timed_out";
  }
  return os;
}
} // namespace
