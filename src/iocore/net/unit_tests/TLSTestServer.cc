/** @file

  An in-process TLS server for unit tests of origin certificate verification.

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

#include "TLSTestServer.h"

#include <catch2/catch_test_macros.hpp>

#include <openssl/pem.h>
#include <openssl/x509v3.h>

extern "C" {
#include <arpa/inet.h>
#include <poll.h>
#include <sys/time.h>
#include <unistd.h>
}

namespace
{
using inknet_test::PKEYPtr;
using inknet_test::server_wait_timeout;
using inknet_test::SSLCtxPtr;
using inknet_test::X509Ptr;

using SSLPtr          = std::unique_ptr<SSL, decltype(&SSL_free)>;
using FilePtr         = std::unique_ptr<FILE, decltype(&fclose)>;
using PKEYCtxPtr      = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using X509NamePtr     = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>;
using OctetStringPtr  = std::unique_ptr<ASN1_OCTET_STRING, decltype(&ASN1_OCTET_STRING_free)>;
using GeneralNamePtr  = std::unique_ptr<GENERAL_NAME, decltype(&GENERAL_NAME_free)>;
using GeneralNamesPtr = std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)>;

PKEYPtr make_key();

// The certificate is self-signed with key and has common name cn and, unless ip_san_octets is empty, a single
// iPAddress subjectAltName holding ip_san_octets.
X509Ptr make_self_signed_cert(EVP_PKEY *key, char const *cn, std::string_view ip_san_octets);

SSLCtxPtr make_server_ctx(X509 *cert, EVP_PKEY *key);

// Bounds blocking reads and writes on fd by server_wait_timeout. Returns whether both bounds were set.
bool set_io_timeouts(int fd);

void set_subject_and_issuer(X509 *cert, char const *cn);
void add_ip_subject_alt_name(X509 *cert, std::string_view ip_octets);
} // namespace

namespace inknet_test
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
  if (!_cert_file.empty()) {
    unlink(_cert_file.c_str());
  }
}

char const *
TLSTestServer::create_cert_file()
{
  char path[] = "/tmp/tls_test_server_cert_XXXXXX";
  int  fd     = mkstemp(path);
  REQUIRE(fd >= 0);
  _cert_file = path;
  FilePtr file{fdopen(fd, "w"), fclose};
  REQUIRE(file != nullptr);
  REQUIRE(PEM_write_X509(file.get(), _cert.get()) == 1);
  return _cert_file.c_str();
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
} // namespace inknet_test

namespace
{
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
} // namespace
