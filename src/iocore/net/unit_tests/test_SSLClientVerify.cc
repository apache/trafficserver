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
#include <ostream>
#include <string_view>
#include <thread>

namespace
{
// 127.0.0.2, an address the test server does not listen on.
constexpr std::string_view other_loopback_v4{"\x7f\x00\x00\x02", 4};

// ::ffff:127.0.0.1, the 16-octet IPv4-mapped form of 127.0.0.1.
constexpr std::string_view loopback_v4_mapped{"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\x7f\x00\x00\x01", 16};

// A stalled handshake must hit the connection's inactivity timeout before the test stops waiting for a result, so
// that the stall is reported as a timeout rather than left unreported.
constexpr auto handshake_inactivity_timeout = std::chrono::seconds(5);
constexpr auto result_wait_timeout          = std::chrono::seconds(10);
static_assert(handshake_inactivity_timeout < result_wait_timeout);

// The server bounds each of its waits, so that its thread exits and the test can join it even if the client never
// connects or never closes the connection. The client's inactivity timeout comes first, so that the client, not the
// server, decides how a stalled handshake is reported.
constexpr auto server_wait_timeout = std::chrono::seconds(10);
static_assert(handshake_inactivity_timeout < server_wait_timeout);

enum class ConnectResult { handshake_completed, handshake_failed, timed_out };

std::ostream &operator<<(std::ostream &os, ConnectResult result);

// Connects without SNI, checking only the server's name, and acting on a mismatch according to policy.
ConnectResult connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy);

// The mapped address keeps v4's port.
swoc::IPEndpoint make_ipv4_mapped(sockaddr const *v4);

EVP_PKEY *make_key();

// The certificate is self-signed with key and has common name cn and a single iPAddress subjectAltName holding
// ip_san_octets.
X509 *make_self_signed_cert(EVP_PKEY *key, char const *cn, std::string_view ip_san_octets);

SSL_CTX *make_server_ctx(X509 *cert, EVP_PKEY *key);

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

  // Whether the server took a client connection and began a TLS handshake on it, so that a failed connect is the
  // client's rejection rather than a server that never served. Waits for the server to finish.
  bool has_served_handshake();

private:
  void listen_on_loopback();
  void serve_one();
  void wait_for_exit();

  EVP_PKEY   *_key  = nullptr;
  X509       *_cert = nullptr;
  SSL_CTX    *_ctx  = nullptr;
  int         _listen_fd{-1};
  sockaddr_in _addr{};
  bool        _accepted{false};
  std::thread _thread;
};

// Connects with sslNetProcessor.connect_re() from an ET_NET thread and reports whether the TLS handshake completed.
class ConnectClient : public Continuation
{
public:
  NetVCOptions opts;

  ConnectClient(sockaddr const *dest);

  ConnectResult connect();

private:
  int start(int event, void *data);
  int handle(int event, void *data);

  // The handshake needs both directions: the write sends the ClientHello and the read receives the reply.
  // The write completes only after the handshake succeeds.
  void start_handshake(NetVConnection *vc);

  void        finish(ConnectResult result);
  void        release_connection();
  static void free_buffer(MIOBuffer *&buf);

  IpEndpoint                  _dest;
  NetVConnection             *_vc        = nullptr;
  MIOBuffer                  *_write_buf = nullptr;
  MIOBuffer                  *_read_buf  = nullptr;
  bool                        _reported{false};
  std::promise<ConnectResult> _done;
};
} // namespace

// Each rejection case has a permissive twin with the same certificate and destination. The twin's handshake completes,
// so the enforced rejection comes from the name check and not from a TLS setup that cannot complete a handshake.

TEST_CASE("Name verification without SNI rejects an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.has_served_handshake());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IP SAN for a different address")
{
  TLSTestServer server{"unrelated.example", other_loopback_v4};

  REQUIRE(connect_with_name_check(server.get_addr(), YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

TEST_CASE("Name verification without SNI rejects an IPv4-mapped IPv6 IP SAN for an IPv4-mapped IPv6 destination")
{
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::ENFORCED) == ConnectResult::handshake_failed);
  REQUIRE(server.has_served_handshake());
}

TEST_CASE("Permissive name verification without SNI completes the handshake despite an IPv4-mapped IPv6 IP SAN for an "
          "IPv4-mapped IPv6 destination")
{
  TLSTestServer    server{"unrelated.example", loopback_v4_mapped};
  swoc::IPEndpoint destination = make_ipv4_mapped(server.get_addr());

  REQUIRE(connect_with_name_check(&destination.sa, YamlSNIConfig::Policy::PERMISSIVE) == ConnectResult::handshake_completed);
}

namespace
{
TLSTestServer::TLSTestServer(char const *cn, std::string_view ip_san_octets)
{
  _key  = make_key();
  _cert = make_self_signed_cert(_key, cn, ip_san_octets);
  _ctx  = make_server_ctx(_cert, _key);
  listen_on_loopback();
  _thread = std::thread([this] { serve_one(); });
}

TLSTestServer::~TLSTestServer()
{
  wait_for_exit();
  close(_listen_fd);
  SSL_CTX_free(_ctx);
  X509_free(_cert);
  EVP_PKEY_free(_key);
}

sockaddr const *
TLSTestServer::get_addr() const
{
  return reinterpret_cast<sockaddr const *>(&_addr);
}

bool
TLSTestServer::has_served_handshake()
{
  wait_for_exit();
  return _accepted;
}

void
TLSTestServer::listen_on_loopback()
{
  _listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(_listen_fd >= 0);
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
  int fd = accept(_listen_fd, nullptr, nullptr);
  if (fd < 0) {
    return;
  }
  if (!set_io_timeouts(fd)) {
    close(fd);
    return;
  }
  SSL *ssl = SSL_new(_ctx);
  if (ssl == nullptr || SSL_set_fd(ssl, fd) != 1) {
    SSL_free(ssl);
    close(fd);
    return;
  }
  _accepted = true;
  if (SSL_accept(ssl) == 1) {
    // Read the client's byte before closing, so the close is not a reset.
    char byte;
    SSL_read(ssl, &byte, 1);
    SSL_shutdown(ssl);
  }
  SSL_free(ssl);
  close(fd);
}

void
TLSTestServer::wait_for_exit()
{
  if (_thread.joinable()) {
    _thread.join();
  }
}

EVP_PKEY *
make_key()
{
  EVP_PKEY     *key = nullptr;
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
  REQUIRE(ctx != nullptr);

  REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
  REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) == 1);
  REQUIRE(EVP_PKEY_keygen(ctx, &key) == 1);
  EVP_PKEY_CTX_free(ctx);
  return key;
}

X509 *
make_self_signed_cert(EVP_PKEY *key, char const *cn, std::string_view ip_san_octets)
{
  X509 *cert = X509_new();
  REQUIRE(cert != nullptr);

  REQUIRE(X509_set_version(cert, 2) == 1);
  REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) == 1);
  REQUIRE(X509_gmtime_adj(X509_getm_notBefore(cert), -60) != nullptr);
  REQUIRE(X509_gmtime_adj(X509_getm_notAfter(cert), 3600) != nullptr);
  REQUIRE(X509_set_pubkey(cert, key) == 1);
  set_subject_and_issuer(cert, cn);
  add_ip_subject_alt_name(cert, ip_san_octets);
  REQUIRE(X509_sign(cert, key, EVP_sha256()) > 0);
  return cert;
}

SSL_CTX *
make_server_ctx(X509 *cert, EVP_PKEY *key)
{
  SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
  REQUIRE(ctx != nullptr);
  REQUIRE(SSL_CTX_use_certificate(ctx, cert) == 1);
  REQUIRE(SSL_CTX_use_PrivateKey(ctx, key) == 1);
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
  X509_NAME *name = X509_NAME_new();
  REQUIRE(name != nullptr);
  REQUIRE(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<unsigned char const *>(cn), -1, -1, 0) == 1);
  REQUIRE(X509_set_subject_name(cert, name) == 1);
  REQUIRE(X509_set_issuer_name(cert, name) == 1);
  X509_NAME_free(name);
}

// Built from GENERAL_NAME objects rather than an extension config string, because not every supported crypto library
// provides X509V3_EXT_conf_nid.
void
add_ip_subject_alt_name(X509 *cert, std::string_view ip_octets)
{
  ASN1_OCTET_STRING *value = ASN1_OCTET_STRING_new();
  REQUIRE(value != nullptr);
  REQUIRE(ASN1_OCTET_STRING_set(value, reinterpret_cast<unsigned char const *>(ip_octets.data()),
                                static_cast<int>(ip_octets.size())) == 1);

  GENERAL_NAME *name = GENERAL_NAME_new();
  REQUIRE(name != nullptr);
  GENERAL_NAME_set0_value(name, GEN_IPADD, value);

  GENERAL_NAMES *names = GENERAL_NAMES_new();
  REQUIRE(names != nullptr);
  REQUIRE(sk_GENERAL_NAME_push(names, name) > 0);
  REQUIRE(X509_add1_ext_i2d(cert, NID_subject_alt_name, names, 0, X509V3_ADD_DEFAULT) == 1);
  GENERAL_NAMES_free(names);
}

ConnectResult
connect_with_name_check(sockaddr const *destination, YamlSNIConfig::Policy policy)
{
  // The client is not deleted: the net system may still hold it after the result is reported.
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
  sslNetProcessor.connect_re(this, &_dest.sa, opts);
  return EVENT_DONE;
}

int
ConnectClient::handle(int event, void *data)
{
  switch (event) {
  case NET_EVENT_OPEN:
    start_handshake(static_cast<NetVConnection *>(data));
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
  _vc->set_inactivity_timeout(HRTIME_SECONDS(handshake_inactivity_timeout.count()));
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
  release_connection();
  _done.set_value(result);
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
