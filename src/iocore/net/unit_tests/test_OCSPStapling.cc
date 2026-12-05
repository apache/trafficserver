/** @file

  Catch based unit tests for OCSP stapling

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

#ifndef LIBINKNET_UNIT_TEST_DIR
#error please set LIBINKNET_UNIT_TEST_DIR
#endif

#define _STR(s)  #s
#define _XSTR(s) _STR(s)

#include "../P_OCSPStapling.h"

#include <catch2/catch_test_macros.hpp>

#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <initializer_list>
#include <memory>
#include <string>

namespace
{
constexpr char OCSP_TEST_SSL_DIR[] = _XSTR(LIBINKNET_UNIT_TEST_DIR) "/../../../../tests/uranium_tests/tls/ssl";

struct BioDeleter {
  void
  operator()(BIO *bio) const
  {
    BIO_free(bio);
  }
};

struct SslCtxDeleter {
  void
  operator()(SSL_CTX *ctx) const
  {
    SSL_CTX_free(ctx);
  }
};

struct X509Deleter {
  void
  operator()(X509 *cert) const
  {
    X509_free(cert);
  }
};

struct X509StackDeleter {
  void
  operator()(STACK_OF(X509) * chain) const
  {
    sk_X509_pop_free(chain, X509_free);
  }
};

using BioPtr       = std::unique_ptr<BIO, BioDeleter>;
using SslCtxPtr    = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using X509Ptr      = std::unique_ptr<X509, X509Deleter>;
using X509StackPtr = std::unique_ptr<STACK_OF(X509), X509StackDeleter>;

X509Ptr
load_cert(std::string const &path)
{
  BioPtr bio{BIO_new_file(path.c_str(), "r")};
  REQUIRE(bio != nullptr);

  X509Ptr cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  REQUIRE(cert != nullptr);
  return cert;
}

X509Ptr
load_test_cert(char const *name)
{
  return load_cert(std::string{OCSP_TEST_SSL_DIR} + "/" + name);
}

// Returns a chain holding a reference to each of the certificates.
X509StackPtr
make_chain(std::initializer_list<X509 *> certs)
{
  X509StackPtr chain{sk_X509_new_null()};
  REQUIRE(chain != nullptr);
  for (X509 *cert : certs) {
    REQUIRE(X509_up_ref(cert) == 1);
    if (sk_X509_push(chain.get(), cert) == 0) {
      X509_free(cert);
      FAIL("sk_X509_push failed");
    }
  }
  return chain;
}

// Returns a server context serving the certificate, with nothing else configured.
SslCtxPtr
make_ctx(X509 *cert)
{
  ssl_stapling_ex_init();

  SslCtxPtr ctx{SSL_CTX_new(TLS_method())};
  REQUIRE(ctx != nullptr);
  REQUIRE(SSL_CTX_use_certificate(ctx.get(), cert) == 1);
  return ctx;
}

} // end anonymous namespace

TEST_CASE("OCSP stapling keeps SSL_CTX certificate map after later init failure", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto good   = load_test_cert("server.ocsp.pem");
  auto bad    = load_test_cert("signed-foo.pem");
  auto ctx    = make_ctx(good.get());
  auto chain  = make_chain({issuer.get()});

  REQUIRE(ssl_stapling_init_cert(ctx.get(), good.get(), chain.get(), "server.ocsp.pem", nullptr));
  CHECK_FALSE(ssl_stapling_init_cert(ctx.get(), bad.get(), chain.get(), "signed-foo.pem", nullptr));
}

TEST_CASE("OCSP stapling finds the issuer in the chain it is given", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto cert   = load_test_cert("server.ocsp.pem");
  auto ctx    = make_ctx(cert.get());
  auto chain  = make_chain({issuer.get()});

  CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
}

TEST_CASE("OCSP stapling does not look for the issuer in the context's chain", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto cert   = load_test_cert("server.ocsp.pem");
  auto ctx    = make_ctx(cert.get());
  auto chain  = make_chain({});

  // The context sends the issuer, but the certificate's chain, as given, does not hold it.
  REQUIRE(SSL_CTX_add1_chain_cert(ctx.get(), issuer.get()) == 1);
  CHECK_FALSE(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
}

TEST_CASE("OCSP stapling looks in the certificate store when the chain does not hold the issuer", "[ssl][ocsp]")
{
  auto issuer    = load_test_cert("ca.ocsp.pem");
  auto cert      = load_test_cert("server.ocsp.pem");
  auto unrelated = load_test_cert("signed-foo.pem");
  auto ctx       = make_ctx(cert.get());
  auto chain     = make_chain({unrelated.get()});

  REQUIRE(X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx.get()), issuer.get()) == 1);
  CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
}

TEST_CASE("OCSP stapling looks in the certificate store when the chain is empty", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto cert   = load_test_cert("server.ocsp.pem");
  auto ctx    = make_ctx(cert.get());
  auto chain  = make_chain({});

  REQUIRE(X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx.get()), issuer.get()) == 1);
  CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
}

TEST_CASE("OCSP stapling looks in the certificate store when there is no chain", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto cert   = load_test_cert("server.ocsp.pem");
  auto ctx    = make_ctx(cert.get());

  REQUIRE(X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx.get()), issuer.get()) == 1);
  CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), nullptr, "server.ocsp.pem", nullptr));
}
