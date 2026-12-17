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

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <unistd.h>

namespace
{
constexpr char   OCSP_TEST_SSL_DIR[] = _XSTR(LIBINKNET_UNIT_TEST_DIR) "/../../../../tests/uranium_tests/tls/ssl";
constexpr size_t STAPLING_DER_LIMIT  = MAX_STAPLING_DER;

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

// Writes contents to a scratch file for the lifetime of the object. The
// constructor cannot assert: a failed REQUIRE would abandon the object before
// it is fully constructed, so the destructor would never remove the file.
// Callers check is_valid() instead.
class TempFile
{
public:
  TempFile(std::string const &name, std::string const &contents)
    : path{std::filesystem::temp_directory_path() / (name + "." + std::to_string(getpid()))}
  {
    std::ofstream out{this->path, std::ios::binary};

    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    out.close();
    this->valid = out.good();
  }
  TempFile(TempFile const &)            = delete;
  TempFile(TempFile &&)                 = delete;
  TempFile &operator=(TempFile const &) = delete;
  TempFile &operator=(TempFile &&)      = delete;
  ~TempFile()
  {
    std::error_code ec;
    std::filesystem::remove(this->path, ec);
  }

  bool
  is_valid() const
  {
    return this->valid;
  }

  std::string
  get_path() const
  {
    return this->path.string();
  }

private:
  std::filesystem::path path;
  bool                  valid = false;
};

// Minimal DER TLV encoder, just enough to hand-build an RFC 6960
// OCSPResponse without depending on OCSPStapling.cc's internal ASN1 types.
std::string
der_tlv(unsigned char tag, std::string const &content)
{
  std::string out(1, static_cast<char>(tag));
  size_t      len = content.size();
  if (len < 0x80) {
    out.push_back(static_cast<char>(len));
  } else {
    std::string len_bytes;
    for (size_t l = len; l > 0; l >>= 8) {
      len_bytes.insert(len_bytes.begin(), static_cast<char>(l & 0xFF));
    }
    out.push_back(static_cast<char>(0x80 | len_bytes.size()));
    out += len_bytes;
  }
  out += content;
  return out;
}

// Builds a syntactically valid OCSPResponse { responseStatus, responseBytes
// { responseType, response } } whose "response" OCTET STRING is exactly
// payload_len bytes. The inner bytes don't need to be a valid
// BasicOCSPResponse: stapling_cache_response() treats them as opaque and
// only re-encodes the outer structure.
std::string
make_ocsp_response_der(size_t payload_len)
{
  std::string const status             = der_tlv(0x0A, std::string(1, '\0')); // ENUMERATED: successful
  std::string const response_type      = der_tlv(0x06, std::string("\x2B\x06\x01\x05\x05\x07\x30\x01\x01", 9));
  std::string const response           = der_tlv(0x04, std::string(payload_len, '\xAA')); // OCTET STRING
  std::string const response_bytes_seq = der_tlv(0x30, response_type + response);
  std::string const response_bytes     = der_tlv(0xA0, response_bytes_seq); // [0] EXPLICIT
  return der_tlv(0x30, status + response_bytes);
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

  REQUIRE(X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx.get()), issuer.get()) == 1);

  SECTION("The chain holds another certificate")
  {
    auto chain = make_chain({unrelated.get()});

    CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
  }
  SECTION("The chain is empty")
  {
    auto chain = make_chain({});

    CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), chain.get(), "server.ocsp.pem", nullptr));
  }
  SECTION("There is no chain")
  {
    CHECK(ssl_stapling_init_cert(ctx.get(), cert.get(), nullptr, "server.ocsp.pem", nullptr));
  }
}

TEST_CASE("OCSP stapling bounds a prefetched response by the stapling cache size", "[ssl][ocsp]")
{
  auto issuer = load_test_cert("ca.ocsp.pem");
  auto good   = load_test_cert("server.ocsp.pem");
  auto ctx    = make_ctx(good.get());
  auto chain  = make_chain({issuer.get()});

  // The TLV headers wrapped around the payload are a constant size for every
  // payload whose length needs two length bytes, so the payload that lands the
  // encoded response exactly on the limit can be derived instead of hard-coded.
  size_t const overhead = make_ocsp_response_der(1024).size() - 1024;

  SECTION("a normally-sized prefetched response is still accepted")
  {
    std::string const path = std::string{OCSP_TEST_SSL_DIR} + "/ocsp_response.der";
    CHECK(ssl_stapling_init_cert(ctx.get(), good.get(), chain.get(), "server.ocsp.pem", path.c_str()));
  }

  // The two sections below differ by a single payload byte, so the only thing
  // that can separate their outcomes is the size check in
  // stapling_cache_response(). Without the accepting side, the rejecting side
  // would also be satisfied by d2i_TS_OCSP_RESPONSE() refusing to parse the
  // hand-built response.
  SECTION("a response that encodes to exactly the cache limit is accepted")
  {
    std::string const der = make_ocsp_response_der(STAPLING_DER_LIMIT - overhead);
    REQUIRE(der.size() == STAPLING_DER_LIMIT);

    TempFile file{"ats_ocsp_at_limit.der", der};
    REQUIRE(file.is_valid());
    CHECK(ssl_stapling_init_cert(ctx.get(), good.get(), chain.get(), "server.ocsp.pem", file.get_path().c_str()));
  }

  SECTION("a response one byte past the cache limit is rejected, not overflowed")
  {
    std::string const der = make_ocsp_response_der(STAPLING_DER_LIMIT - overhead + 1);
    REQUIRE(der.size() == STAPLING_DER_LIMIT + 1);

    TempFile file{"ats_ocsp_over_limit.der", der};
    REQUIRE(file.is_valid());
    CHECK_FALSE(ssl_stapling_init_cert(ctx.get(), good.get(), chain.get(), "server.ocsp.pem", file.get_path().c_str()));
  }
}
