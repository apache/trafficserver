/** @file

  Catch based unit tests for matching an IP address against the iPAddress
  subjectAltNames of a certificate.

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

#include <tscore/X509HostnameValidator.h>

#include <catch2/catch_test_macros.hpp>

#include <openssl/evp.h>
#include <openssl/x509v3.h>

#include <string_view>

namespace
{
/// A signed certificate with common name @a cn and, if @a san is not null, the single subjectAltName @a san.
X509     *make_cert(char const *cn, char const *san);
EVP_PKEY *make_key();
void      add_subject_alt_name(X509 *cert, char const *san);

/// The four octets of 127.0.0.1, as an iPAddress subjectAltName holds them.
constexpr char loopback_v4[] = {'\x7f', '\x00', '\x00', '\x01'};

/// The four octets of 65.66.67.68, which read as the text "ABCD".
constexpr char printable_v4[] = {'A', 'B', 'C', 'D'};

/// The sixteen octets of ::1.
constexpr char loopback_v6[] = {'\x00', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00',
                                '\x00', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00', '\x01'};
} // namespace

TEST_CASE("has_ip_san matches an iPAddress subjectAltName with the same octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", "IP:127.0.0.1");

  REQUIRE(has_ip_san(cert, std::string_view{loopback_v4, sizeof(loopback_v4)}));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match a common name whose text equals the address octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("ABCD", nullptr);

  REQUIRE_FALSE(has_ip_san(cert, std::string_view{printable_v4, sizeof(printable_v4)}));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match an iPAddress subjectAltName for a different address", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", "IP:10.0.0.1");

  REQUIRE_FALSE(has_ip_san(cert, std::string_view{loopback_v4, sizeof(loopback_v4)}));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match a dNSName subjectAltName whose text equals the address octets",
          "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", "DNS:ABCD");

  REQUIRE_FALSE(has_ip_san(cert, std::string_view{printable_v4, sizeof(printable_v4)}));
  X509_free(cert);
}

TEST_CASE("has_ip_san matches an IPv6 iPAddress subjectAltName with the same octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", "IP:::1");

  REQUIRE(has_ip_san(cert, std::string_view{loopback_v6, sizeof(loopback_v6)}));
  X509_free(cert);
}

namespace
{
X509 *
make_cert(char const *cn, char const *san)
{
  EVP_PKEY *key  = make_key();
  X509     *cert = X509_new();
  REQUIRE(cert != nullptr);

  // X509_new does not document the initial serial number or validity, so set them explicitly.
  REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) == 1);
  REQUIRE(X509_gmtime_adj(X509_getm_notBefore(cert), -60) != nullptr);
  REQUIRE(X509_gmtime_adj(X509_getm_notAfter(cert), 3600) != nullptr);
  REQUIRE(X509_set_pubkey(cert, key) == 1);
  // Some OpenSSL versions return the certificate's own name as const, so build the name separately and set a copy.
  X509_NAME *name = X509_NAME_new();
  REQUIRE(name != nullptr);
  REQUIRE(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<unsigned char const *>(cn), -1, -1, 0) == 1);
  REQUIRE(X509_set_subject_name(cert, name) == 1);
  REQUIRE(X509_set_issuer_name(cert, name) == 1);
  X509_NAME_free(name);
  if (san != nullptr) {
    add_subject_alt_name(cert, san);
  }
  REQUIRE(X509_sign(cert, key, EVP_sha256()) > 0);
  EVP_PKEY_free(key);
  return cert;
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

void
add_subject_alt_name(X509 *cert, char const *san)
{
  X509V3_CTX v3;
  X509V3_set_ctx(&v3, cert, cert, nullptr, nullptr, 0);
  X509_EXTENSION *ext = X509V3_EXT_conf_nid(nullptr, &v3, NID_subject_alt_name, san);
  REQUIRE(ext != nullptr);
  REQUIRE(X509_add_ext(cert, ext, -1) == 1);
  X509_EXTENSION_free(ext);
}
} // namespace
