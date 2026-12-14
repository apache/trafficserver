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

#include <tscore/ink_inet.h>
#include <tscore/ink_memory.h>
#include <iocore/eventsystem/EventSystem.h>

#include <catch2/catch_test_macros.hpp>

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

extern "C" {
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
}

#include <chrono>
#include <future>
#include <memory>
#include <ostream>
#include <string_view>
#include <thread>

namespace
{
using namespace std::chrono_literals;

using X509Ptr         = std::unique_ptr<X509, decltype(&X509_free)>;
using PKEYPtr         = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using SSLCtxPtr       = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SSLPtr          = std::unique_ptr<SSL, decltype(&SSL_free)>;
using PKEYCtxPtr      = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using X509NamePtr     = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>;
using OctetStringPtr  = std::unique_ptr<ASN1_OCTET_STRING, decltype(&ASN1_OCTET_STRING_free)>;
using GeneralNamePtr  = std::unique_ptr<GENERAL_NAME, decltype(&GENERAL_NAME_free)>;
using GeneralNamesPtr = std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)>;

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

// The server bounds each of its waits, so that its thread exits and the test can join it even if the client never
// connects or never closes the connection. The client's timeout comes first, so that a stalled handshake is reported
// as a timeout and not as the rejection that the server's disconnect would look like.
constexpr auto server_wait_timeout = 10s;
static_assert(handshake_active_timeout < server_wait_timeout);

enum class ConnectResult { handshake_completed, handshake_failed, timed_out };

std::ostream &operator<<(std::ostream &os, ConnectResult result);

// Connects without SNI, checking only the server's name, and acting on a mismatch according to policy.
ConnectResult connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy);

// The mapped address keeps v4's port.
swoc::IPEndpoint make_ipv4_mapped(sockaddr const *v4);

// Whether an IPv6 socket can connect to an IPv4-mapped address here. Some hosts disable IPv6 or mapped addresses, and
// there a mapped-destination case would fail on the connect before verification is reached.
bool can_connect_ipv4_mapped();

PKEYPtr make_key();

// The certificate is self-signed with key and has common name cn and, unless ip_san_octets is empty, a single
// iPAddress subjectAltName holding ip_san_octets.
X509Ptr make_self_signed_cert(EVP_PKEY *key, char const *cn, std::string_view ip_san_octets);

SSLCtxPtr make_server_ctx(X509 *cert, EVP_PKEY *key);

// Bounds blocking reads and writes on fd by server_wait_timeout. Returns whether both bounds were set.
bool set_io_timeouts(int fd);

void set_subject_and_issuer(X509 *cert, char const *cn);
void add_ip_subject_alt_name(X509 *cert, std::string_view ip_octets);

// A TLS server on 127.0.0.1 that accepts one connection and completes the handshake if the client allows it.
class TLSTestServer
{
public:
  TLSTestServer(char const *cn, std::string_view ip_san_octets);
  ~TLSTestServer();

  sockaddr const *get_addr() const;

  // Waits for the server to finish, then reports whether it took a client connection and began a TLS handshake on it,
  // so that a failed connect is the client's rejection rather than a server that never served.
  bool wait_for_handshake_attempt();

private:
  void listen_on_loopback();
  void serve_one();
  void wait_for_exit();

  PKEYPtr       _key{nullptr, EVP_PKEY_free};
  X509Ptr       _cert{nullptr, X509_free};
  SSLCtxPtr     _ctx{nullptr, SSL_CTX_free};
  ats_scoped_fd _listen_fd;
  sockaddr_in   _addr{};
  bool          _accepted{false};
  std::thread   _thread;
};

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
TLSTestServer::TLSTestServer(char const *cn, std::string_view ip_san_octets)
{
  _key  = make_key();
  _cert = make_self_signed_cert(_key.get(), cn, ip_san_octets);
  _ctx  = make_server_ctx(_cert.get(), _key.get());
  listen_on_loopback();
  _thread = std::thread([this] { serve_one(); });
}

TLSTestServer::~TLSTestServer()
{
  wait_for_exit();
}

sockaddr const *
TLSTestServer::get_addr() const
{
  return reinterpret_cast<sockaddr const *>(&_addr);
}

bool
TLSTestServer::wait_for_handshake_attempt()
{
  wait_for_exit();
  return _accepted;
}

void
TLSTestServer::listen_on_loopback()
{
  _listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(_listen_fd.isValid());
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(bind(_listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
  REQUIRE(listen(_listen_fd, 1) == 0);
  socklen_t len = sizeof(_addr);
  REQUIRE(getsockname(_listen_fd, reinterpret_cast<sockaddr *>(&_addr), &len) == 0);
}

void
TLSTestServer::serve_one()
{
  pollfd pfd{_listen_fd, POLLIN, 0};
  if (poll(&pfd, 1, std::chrono::milliseconds(server_wait_timeout).count()) <= 0) {
    return;
  }
  ats_scoped_fd fd{accept(_listen_fd, nullptr, nullptr)};
  if (!fd.isValid() || !set_io_timeouts(fd)) {
    return;
  }
  SSLPtr ssl{SSL_new(_ctx.get()), SSL_free};
  if (ssl == nullptr || SSL_set_fd(ssl.get(), fd) != 1) {
    return;
  }
  _accepted = true;
  if (SSL_accept(ssl.get()) == 1) {
    // Read the client's byte before closing, so the close is not a reset.
    char byte;
    SSL_read(ssl.get(), &byte, 1);
    SSL_shutdown(ssl.get());
  }
}

void
TLSTestServer::wait_for_exit()
{
  if (_thread.joinable()) {
    _thread.join();
  }
}

PKEYPtr
make_key()
{
  PKEYCtxPtr ctx{EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free};
  REQUIRE(ctx != nullptr);

  REQUIRE(EVP_PKEY_keygen_init(ctx.get()) == 1);
  REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) == 1);
  EVP_PKEY *key = nullptr;
  REQUIRE(EVP_PKEY_keygen(ctx.get(), &key) == 1);
  return PKEYPtr{key, EVP_PKEY_free};
}

X509Ptr
make_self_signed_cert(EVP_PKEY *key, char const *cn, std::string_view ip_san_octets)
{
  X509Ptr cert{X509_new(), X509_free};
  REQUIRE(cert != nullptr);

  REQUIRE(X509_set_version(cert.get(), 2) == 1);
  REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1) == 1);
  REQUIRE(X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60) != nullptr);
  REQUIRE(X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600) != nullptr);
  REQUIRE(X509_set_pubkey(cert.get(), key) == 1);
  set_subject_and_issuer(cert.get(), cn);
  if (!ip_san_octets.empty()) {
    add_ip_subject_alt_name(cert.get(), ip_san_octets);
  }
  REQUIRE(X509_sign(cert.get(), key, EVP_sha256()) > 0);
  return cert;
}

SSLCtxPtr
make_server_ctx(X509 *cert, EVP_PKEY *key)
{
  SSLCtxPtr ctx{SSL_CTX_new(TLS_server_method()), SSL_CTX_free};
  REQUIRE(ctx != nullptr);
  REQUIRE(SSL_CTX_use_certificate(ctx.get(), cert) == 1);
  REQUIRE(SSL_CTX_use_PrivateKey(ctx.get(), key) == 1);
  return ctx;
}

bool
set_io_timeouts(int fd)
{
  timeval const timeout{static_cast<time_t>(server_wait_timeout.count()), 0};

  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
         setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
}

// Some OpenSSL versions return the certificate's own name as const, so build the name separately and set a copy.
void
set_subject_and_issuer(X509 *cert, char const *cn)
{
  X509NamePtr name{X509_NAME_new(), X509_NAME_free};
  REQUIRE(name != nullptr);
  REQUIRE(X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, reinterpret_cast<unsigned char const *>(cn), -1, -1, 0) == 1);
  REQUIRE(X509_set_subject_name(cert, name.get()) == 1);
  REQUIRE(X509_set_issuer_name(cert, name.get()) == 1);
}

// Built from GENERAL_NAME objects rather than an extension config string, because not every supported crypto library
// provides X509V3_EXT_conf_nid.
void
add_ip_subject_alt_name(X509 *cert, std::string_view ip_octets)
{
  OctetStringPtr value{ASN1_OCTET_STRING_new(), ASN1_OCTET_STRING_free};
  REQUIRE(value != nullptr);
  REQUIRE(ASN1_OCTET_STRING_set(value.get(), reinterpret_cast<unsigned char const *>(ip_octets.data()),
                                static_cast<int>(ip_octets.size())) == 1);

  GeneralNamePtr name{GENERAL_NAME_new(), GENERAL_NAME_free};
  REQUIRE(name != nullptr);
  GENERAL_NAME_set0_value(name.get(), GEN_IPADD, value.release());

  GeneralNamesPtr names{GENERAL_NAMES_new(), GENERAL_NAMES_free};
  REQUIRE(names != nullptr);
  REQUIRE(sk_GENERAL_NAME_push(names.get(), name.get()) > 0);
  name.release();
  REQUIRE(X509_add1_ext_i2d(cert, NID_subject_alt_name, names.get(), 0, X509V3_ADD_DEFAULT) == 1);
}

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
