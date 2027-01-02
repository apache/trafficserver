/** @file

  Catch based unit tests for ssl::clear_error_queue_before_ssl_io() in P_SSLUtils.h.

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

#include "../P_SSLUtils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>

namespace
{
constexpr int    max_handshake_rounds = 32;
constexpr long   cert_lifetime_s      = 3600;
constexpr size_t bio_size             = 2 * SSL3_RT_MAX_PLAIN_LENGTH;

struct SSLDeleter {
  void
  operator()(SSL *s) const
  {
    SSL_free(s);
  }
  void
  operator()(SSL_CTX *c) const
  {
    SSL_CTX_free(c);
  }
  void
  operator()(EVP_PKEY *k) const
  {
    EVP_PKEY_free(k);
  }
  void
  operator()(EVP_PKEY_CTX *k) const
  {
    EVP_PKEY_CTX_free(k);
  }
  void
  operator()(X509 *x) const
  {
    X509_free(x);
  }
};

// Leaves no stale error for later test_net cases, even when a REQUIRE fails.
struct ErrorQueueGuard {
  ~ErrorQueueGuard() { ERR_clear_error(); }
};

using SSLPtr     = std::unique_ptr<SSL, SSLDeleter>;
using SSLCtxPtr  = std::unique_ptr<SSL_CTX, SSLDeleter>;
using PKeyPtr    = std::unique_ptr<EVP_PKEY, SSLDeleter>;
using PKeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, SSLDeleter>;
using X509Ptr    = std::unique_ptr<X509, SSLDeleter>;

void
push_stale_error()
{
#if defined(ERR_raise)
  ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
#else
  ERR_put_error(ERR_LIB_SSL, 0, ERR_R_INTERNAL_ERROR, __FILE__, __LINE__);
#endif
}

PKeyPtr
make_key()
{
  EVP_PKEY  *pkey = nullptr;
  PKeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr));
  REQUIRE(kctx != nullptr);
  REQUIRE(EVP_PKEY_keygen_init(kctx.get()) == 1);
  REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx.get(), NID_X9_62_prime256v1) == 1);
  REQUIRE(EVP_PKEY_keygen(kctx.get(), &pkey) == 1);
  return PKeyPtr(pkey);
}

X509Ptr
make_self_signed(EVP_PKEY *pkey)
{
  X509Ptr cert(X509_new());
  REQUIRE(cert != nullptr);
  REQUIRE(X509_set_version(cert.get(), 2) == 1);
  REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1) == 1);
  REQUIRE(X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0) != nullptr);
  REQUIRE(X509_gmtime_adj(X509_getm_notAfter(cert.get()), cert_lifetime_s) != nullptr);
  REQUIRE(X509_set_pubkey(cert.get(), pkey) == 1);
  X509_NAME *name = X509_NAME_new();
  REQUIRE(name != nullptr);
  REQUIRE(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("test"), -1, -1, 0) == 1);
  REQUIRE(X509_set_subject_name(cert.get(), name) == 1);
  REQUIRE(X509_set_issuer_name(cert.get(), name) == 1);
  X509_NAME_free(name);
  REQUIRE(X509_sign(cert.get(), pkey, EVP_sha256()) > 0);
  return cert;
}

// A client and server at one TLS version, joined by an in-memory BIO pair, with the handshake complete.
struct TLSPair {
  SSLCtxPtr client_ctx{SSL_CTX_new(TLS_method())};
  SSLCtxPtr server_ctx{SSL_CTX_new(TLS_method())};
  SSLPtr    client;
  SSLPtr    server;

  explicit TLSPair(uint16_t version)
  {
    REQUIRE(client_ctx != nullptr);
    REQUIRE(server_ctx != nullptr);
    for (SSL_CTX *ctx : {client_ctx.get(), server_ctx.get()}) {
      REQUIRE(SSL_CTX_set_min_proto_version(ctx, version) == 1);
      REQUIRE(SSL_CTX_set_max_proto_version(ctx, version) == 1);
    }
    PKeyPtr key  = make_key();
    X509Ptr cert = make_self_signed(key.get());
    REQUIRE(SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1);
    REQUIRE(SSL_CTX_use_PrivateKey(server_ctx.get(), key.get()) == 1);
    SSL_CTX_set_verify(client_ctx.get(), SSL_VERIFY_NONE, nullptr);

    client.reset(SSL_new(client_ctx.get()));
    server.reset(SSL_new(server_ctx.get()));
    REQUIRE(client != nullptr);
    REQUIRE(server != nullptr);

    BIO *client_bio = nullptr;
    BIO *server_bio = nullptr;
    REQUIRE(BIO_new_bio_pair(&client_bio, bio_size, &server_bio, bio_size) == 1);
    SSL_set_bio(client.get(), client_bio, client_bio);
    SSL_set_bio(server.get(), server_bio, server_bio);
    SSL_set_connect_state(client.get());
    SSL_set_accept_state(server.get());

    bool client_done = false;
    bool server_done = false;
    for (int i = 0; i < max_handshake_rounds && !(client_done && server_done); ++i) {
      client_done = client_done || SSL_do_handshake(client.get()) == 1;
      server_done = server_done || SSL_do_handshake(server.get()) == 1;
    }
    REQUIRE(client_done);
    REQUIRE(server_done);
    REQUIRE(SSL_version(client.get()) == version);
    ERR_clear_error();
  }

  // Consumes post-handshake messages so the client's next read would block.
  void
  drain_client()
  {
    char byte;
    ssl::clear_error_queue_before_ssl_io();
    int r = SSL_read(client.get(), &byte, 1);
    REQUIRE(SSL_get_error(client.get(), r) == SSL_ERROR_WANT_READ);
  }
};
} // namespace

TEST_CASE("clear_error_queue_before_ssl_io clears only where SSL I/O does not", "[ssl][error_queue]")
{
  ErrorQueueGuard guard;
  ERR_clear_error();

  push_stale_error();
  ssl::clear_error_queue_before_ssl_io();
#if defined(OPENSSL_IS_BORINGSSL) || defined(OPENSSL_IS_AWSLC)
  CHECK(ERR_peek_error() != 0);
#else
  CHECK(ERR_peek_error() == 0);
#endif
}

TEST_CASE("A stale error does not turn a would-block SSL_read into SSL_ERROR_SSL", "[ssl][error_queue]")
{
  ErrorQueueGuard guard;
  const uint16_t  version = GENERATE(as<uint16_t>{}, TLS1_2_VERSION, TLS1_3_VERSION);
  CAPTURE(version);
  TLSPair tls(version);
  char    buf[1];

  tls.drain_client();

  push_stale_error();
  ssl::clear_error_queue_before_ssl_io();
  int r = SSL_read(tls.client.get(), buf, sizeof(buf));
  CHECK(r <= 0);
  CHECK(SSL_get_error(tls.client.get(), r) == SSL_ERROR_WANT_READ);
  CHECK(ERR_peek_error() == 0);
}

TEST_CASE("A stale error does not turn a would-block SSL_write into SSL_ERROR_SSL", "[ssl][error_queue]")
{
  ErrorQueueGuard guard;
  const uint16_t  version = GENERATE(as<uint16_t>{}, TLS1_2_VERSION, TLS1_3_VERSION);
  CAPTURE(version);
  TLSPair tls(version);
  // The server never reads, so the client's half of the BIO pair fills.
  static char      buf[SSL3_RT_MAX_PLAIN_LENGTH] = {};
  constexpr size_t max_writes                    = bio_size / sizeof(buf) + 2;

  int r = 0;
  for (size_t i = 0; i < max_writes; ++i) {
    ssl::clear_error_queue_before_ssl_io();
    r = SSL_write(tls.client.get(), buf, sizeof(buf));
    if (r <= 0) {
      break;
    }
  }
  REQUIRE(r <= 0);
  REQUIRE(SSL_get_error(tls.client.get(), r) == SSL_ERROR_WANT_WRITE);

  // Retry as SSLNetVConnection does on WANT_WRITE.
  push_stale_error();
  ssl::clear_error_queue_before_ssl_io();
  r = SSL_write(tls.client.get(), buf, sizeof(buf));
  CHECK(r <= 0);
  CHECK(SSL_get_error(tls.client.get(), r) == SSL_ERROR_WANT_WRITE);
  CHECK(ERR_peek_error() == 0);
}

TEST_CASE("A stale error does not turn close_notify into SSL_ERROR_SSL", "[ssl][error_queue]")
{
  ErrorQueueGuard guard;
  const uint16_t  version = GENERATE(as<uint16_t>{}, TLS1_2_VERSION, TLS1_3_VERSION);
  CAPTURE(version);
  TLSPair tls(version);
  char    buf[1];

  tls.drain_client();
  // 0: close_notify sent, none received yet.
  REQUIRE(SSL_shutdown(tls.server.get()) == 0);

  push_stale_error();
  ssl::clear_error_queue_before_ssl_io();
  int r = SSL_read(tls.client.get(), buf, sizeof(buf));
  CHECK(r == 0);
  CHECK(SSL_get_error(tls.client.get(), r) == SSL_ERROR_ZERO_RETURN);
  CHECK(ERR_peek_error() == 0);
}

TEST_CASE("A stale error does not outlive a successful SSL_read", "[ssl][error_queue]")
{
  ErrorQueueGuard guard;
  const uint16_t  version = GENERATE(as<uint16_t>{}, TLS1_2_VERSION, TLS1_3_VERSION);
  CAPTURE(version);
  TLSPair        tls(version);
  constexpr char payload[] = "payload";
  char           buf[sizeof(payload)];

  tls.drain_client();
  REQUIRE(SSL_write(tls.server.get(), payload, sizeof(payload)) == static_cast<int>(sizeof(payload)));

  push_stale_error();
  ssl::clear_error_queue_before_ssl_io();
  int r = SSL_read(tls.client.get(), buf, sizeof(buf));
  REQUIRE(r == static_cast<int>(sizeof(payload)));
  CHECK(std::memcmp(buf, payload, sizeof(payload)) == 0);
  CHECK(ERR_peek_error() == 0);
}
