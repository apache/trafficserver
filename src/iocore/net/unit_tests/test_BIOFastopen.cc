/** @file

  Catch based unit tests for the ATS socket BIO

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

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "../BIO_fastopen.h"

#include <openssl/ssl.h>

#if defined(__linux__) && defined(SSL_OP_ENABLE_KTLS) && !defined(OPENSSL_NO_KTLS) && __has_include(<linux/tls.h>)
#define TEST_LIBRARY_KTLS 1
#include "LoopbackPair.h"

#include <fcntl.h>
#include <linux/tls.h>
#include <memory>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <poll.h>
#include <string_view>

#ifndef SOL_TLS
#undef TEST_LIBRARY_KTLS
#endif
#endif

#ifdef SSL_OP_ENABLE_KTLS
TEST_CASE("BIO_fastopen_new_for_ssl clears SSL_OP_ENABLE_KTLS", "[bio_fastopen]")
{
  constexpr int NO_FD = -1;

  struct Case {
    const char *description;
    bool        option_on_ctx;
  };
  auto [description, option_on_ctx] = GENERATE(Case{"option set on the SSL_CTX", true}, Case{"option set on the SSL", false});
  CAPTURE(description);

  SSL_CTX *ctx = SSL_CTX_new(TLS_method());
  REQUIRE(ctx != nullptr);
  if (option_on_ctx) {
    // As an OpenSSL system config with Options = KTLS does.
    SSL_CTX_set_options(ctx, SSL_OP_ENABLE_KTLS);
  }
  SSL *ssl = SSL_new(ctx);
  REQUIRE(ssl != nullptr);
  if (!option_on_ctx) {
    SSL_set_options(ssl, SSL_OP_ENABLE_KTLS);
  }
  REQUIRE((SSL_get_options(ssl) & SSL_OP_ENABLE_KTLS) != 0);

  BIO *bio = BIO_fastopen_new_for_ssl(ssl, NO_FD);
  REQUIRE(bio != nullptr);
  SSL_set_bio(ssl, bio, bio);
  CHECK((SSL_get_options(ssl) & SSL_OP_ENABLE_KTLS) == 0);

  SSL_free(ssl);
  SSL_CTX_free(ctx);
}
#endif

#ifdef TEST_LIBRARY_KTLS
namespace
{
constexpr int  IO_TIMEOUT_MS   = 5000;
constexpr long CERT_LIFETIME_S = 24 * 60 * 60;

constexpr std::string_view CLIENT_DATA{"client to server"};
constexpr std::string_view SERVER_DATA{"server to client"};

using SSLCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

// Whether the kernel holds TLS keys on fd for direction, TLS_TX or TLS_RX.
bool
kernel_tls_engaged(int fd, int direction)
{
  tls_crypto_info info{};
  socklen_t       len = sizeof(info);
  return getsockopt(fd, SOL_TLS, direction, &info, &len) == 0;
}

// Self-signed P-256 server with kTLS off, even under a system config that sets it, so only the client is under test.
SSLCtxPtr
make_server_ctx()
{
  EVP_PKEY *pkey = EVP_EC_gen("P-256");
  REQUIRE(pkey != nullptr);
  X509 *x509 = X509_new();
  REQUIRE(x509 != nullptr);
  ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
  X509_gmtime_adj(X509_getm_notBefore(x509), 0);
  X509_gmtime_adj(X509_getm_notAfter(x509), CERT_LIFETIME_S);
  REQUIRE(X509_set_pubkey(x509, pkey) == 1);
  X509_NAME *name = X509_NAME_new();
  REQUIRE(name != nullptr);
  REQUIRE(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0) ==
          1);
  REQUIRE(X509_set_subject_name(x509, name) == 1);
  REQUIRE(X509_set_issuer_name(x509, name) == 1);
  X509_NAME_free(name);
  REQUIRE(X509_sign(x509, pkey, EVP_sha256()) > 0);

  SSLCtxPtr ctx{SSL_CTX_new(TLS_server_method()), &SSL_CTX_free};
  REQUIRE(ctx != nullptr);
  SSL_CTX_clear_options(ctx.get(), SSL_OP_ENABLE_KTLS);
  REQUIRE(SSL_CTX_use_certificate(ctx.get(), x509) == 1);
  REQUIRE(SSL_CTX_use_PrivateKey(ctx.get(), pkey) == 1);
  X509_free(x509);
  EVP_PKEY_free(pkey);
  return ctx;
}

void
set_nonblocking(int fd)
{
  int flags = fcntl(fd, F_GETFL);
  REQUIRE(flags >= 0);
  REQUIRE(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
}

// The poll events for the I/O that ret, from an SSL call on ssl, wants; 0 if it wants none.
short
io_events(SSL *ssl, int ret)
{
  switch (SSL_get_error(ssl, ret)) {
  case SSL_ERROR_WANT_READ:
    return POLLIN;
  case SSL_ERROR_WANT_WRITE:
    return POLLOUT;
  default:
    return 0;
  }
}

// Waits for fd to be ready for the I/O that ret, from an SSL call on ssl, wants; false if it wants none.
bool
wait_for_io(SSL *ssl, int fd, int ret)
{
  short events = io_events(ssl, ret);
  if (events == 0) {
    return false;
  }
  pollfd p{fd, events, 0};
  REQUIRE(poll(&p, 1, IO_TIMEOUT_MS) == 1);
  return true;
}

// Retries op while it wants I/O; returns its last result.
template <typename Op>
int
complete(SSL *ssl, int fd, Op op)
{
  int ret;
  do {
    ret = op();
  } while (ret <= 0 && wait_for_io(ssl, fd, ret));
  return ret;
}

// A non-blocking loopback TLS connection: the server on the library socket BIO, the client's BIO left to the test.
struct TLSLoopback {
  LoopbackPair pair;
  SSL         *server = nullptr;
  SSL         *client = nullptr;

  TLSLoopback(SSL_CTX *server_ctx, SSL_CTX *client_ctx)
  {
    set_nonblocking(pair.client);
    set_nonblocking(pair.server);
    server = SSL_new(server_ctx);
    REQUIRE(server != nullptr);
    REQUIRE(SSL_set_fd(server, pair.server) == 1);
    client = SSL_new(client_ctx);
    REQUIRE(client != nullptr);
  }

  ~TLSLoopback()
  {
    SSL_free(client);
    SSL_free(server);
  }

  TLSLoopback(const TLSLoopback &)            = delete;
  TLSLoopback &operator=(const TLSLoopback &) = delete;

  void
  handshake()
  {
    int   c            = SSL_connect(client);
    int   s            = 0;
    short client_wants = io_events(client, c);
    short server_wants = POLLIN;
    REQUIRE((c == 1 || client_wants != 0));
    while (c != 1 || s != 1) {
      pollfd fds[] = {
        {c == 1 ? -1 : pair.client, client_wants, 0},
        {s == 1 ? -1 : pair.server, server_wants, 0},
      };
      REQUIRE(poll(fds, 2, IO_TIMEOUT_MS) > 0);
      if (fds[0].revents != 0) {
        c            = SSL_connect(client);
        client_wants = io_events(client, c);
        REQUIRE((c == 1 || client_wants != 0));
      }
      if (fds[1].revents != 0) {
        s            = SSL_accept(server);
        server_wants = io_events(server, s);
        REQUIRE((s == 1 || server_wants != 0));
      }
    }
  }

  // Application data both ways, then the client's close_notify alert.
  void
  check_round_trip_and_close()
  {
    char buf[CLIENT_DATA.size() + SERVER_DATA.size()];
    REQUIRE(complete(client, pair.client, [&] { return SSL_write(client, CLIENT_DATA.data(), CLIENT_DATA.size()); }) ==
            static_cast<int>(CLIENT_DATA.size()));
    int n = complete(server, pair.server, [&] { return SSL_read(server, buf, sizeof(buf)); });
    REQUIRE(n > 0);
    CHECK(std::string_view{buf, static_cast<size_t>(n)} == CLIENT_DATA);

    REQUIRE(complete(server, pair.server, [&] { return SSL_write(server, SERVER_DATA.data(), SERVER_DATA.size()); }) ==
            static_cast<int>(SERVER_DATA.size()));
    n = complete(client, pair.client, [&] { return SSL_read(client, buf, sizeof(buf)); });
    REQUIRE(n > 0);
    CHECK(std::string_view{buf, static_cast<size_t>(n)} == SERVER_DATA);

    int ret;
    while ((ret = SSL_shutdown(client)) < 0) {
      REQUIRE(wait_for_io(client, pair.client, ret));
    }
    ret = complete(server, pair.server, [&] { return SSL_read(server, buf, sizeof(buf)); });
    CHECK(ret == 0);
    CHECK(SSL_get_error(server, ret) == SSL_ERROR_ZERO_RETURN);
  }
};

void
check_userspace_tls(TLSLoopback &conn, BIO *bio)
{
  CHECK_FALSE(kernel_tls_engaged(conn.pair.client, TLS_TX));
  CHECK_FALSE(kernel_tls_engaged(conn.pair.client, TLS_RX));
  CHECK_FALSE(BIO_get_ktls_send(bio));
  CHECK_FALSE(BIO_get_ktls_recv(bio));
  conn.check_round_trip_and_close();
}
} // namespace

TEST_CASE("BIO_s_fastopen keeps TLS in userspace with SSL_OP_ENABLE_KTLS", "[bio_fastopen][ktls]")
{
  // The ctrl guard alone keeps TLS in userspace; only the option check depends on the factory's clear.
  struct Case {
    const char *description;
    bool        option_on_ctx;
    bool        option_on_ssl_after_factory;
    bool        option_expected_after_setup;
  };
  auto [description, option_on_ctx, option_on_ssl_after_factory, option_expected_after_setup] =
    GENERATE(Case{"option set on the SSL after the factory: the ctrl refuses", false, true, true},
             Case{"option set on the SSL_CTX before the factory: the factory clears it", true, false, false});
  CAPTURE(description);

  SSLCtxPtr server_ctx = make_server_ctx();
  SSLCtxPtr client_ctx{SSL_CTX_new(TLS_client_method()), &SSL_CTX_free};
  REQUIRE(client_ctx != nullptr);

  // Control: the library socket BIO with the option engages kTLS where the host and library can.
  {
    TLSLoopback control{server_ctx.get(), client_ctx.get()};
    REQUIRE(SSL_set_fd(control.client, control.pair.client) == 1);
    SSL_set_options(control.client, SSL_OP_ENABLE_KTLS);
    control.handshake();
    if (!kernel_tls_engaged(control.pair.client, TLS_TX)) {
      SKIP("kTLS unavailable on this host");
    }
    CHECK(BIO_get_ktls_send(SSL_get_wbio(control.client)));
  }

  if (option_on_ctx) {
    SSL_CTX_set_options(client_ctx.get(), SSL_OP_ENABLE_KTLS);
  }
  TLSLoopback conn{server_ctx.get(), client_ctx.get()};
  BIO        *bio = BIO_fastopen_new_for_ssl(conn.client, conn.pair.client);
  REQUIRE(bio != nullptr);
  SSL_set_bio(conn.client, bio, bio);
  if (option_on_ssl_after_factory) {
    SSL_set_options(conn.client, SSL_OP_ENABLE_KTLS);
  }
  CHECK(((SSL_get_options(conn.client) & SSL_OP_ENABLE_KTLS) != 0) == option_expected_after_setup);
  conn.handshake();
  check_userspace_tls(conn, bio);
}
#endif
