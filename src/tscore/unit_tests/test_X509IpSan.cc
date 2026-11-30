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

#include <optional>
#include <string_view>

namespace
{
// type is GEN_IPADD with the address octets in value, or GEN_DNS with the name's text.
struct SubjectAltName {
  int              type;
  std::string_view value;
};

// The certificate has common name cn and, if san is set, that single subjectAltName.
X509     *make_cert(char const *cn, std::optional<SubjectAltName> san);
EVP_PKEY *make_key();
void      set_subject_and_issuer(X509 *cert, char const *cn);
void      add_subject_alt_name(X509 *cert, SubjectAltName const &san);

// 127.0.0.1
constexpr std::string_view loopback_v4{"\x7f\x00\x00\x01", 4};

// 10.0.0.1
constexpr std::string_view other_v4{"\x0a\x00\x00\x01", 4};

// 65.66.67.68, whose octets read as the text "ABCD"
constexpr std::string_view printable_v4{"ABCD", 4};

// ::1
constexpr std::string_view loopback_v6{"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01", 16};
} // namespace

TEST_CASE("has_ip_san matches an iPAddress subjectAltName with the same octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", SubjectAltName{GEN_IPADD, loopback_v4});

  REQUIRE(has_ip_san(cert, loopback_v4));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match a common name whose text equals the address octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("ABCD", std::nullopt);

  REQUIRE_FALSE(has_ip_san(cert, printable_v4));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match an iPAddress subjectAltName for a different address", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", SubjectAltName{GEN_IPADD, other_v4});

  REQUIRE_FALSE(has_ip_san(cert, loopback_v4));
  X509_free(cert);
}

TEST_CASE("has_ip_san does not match a dNSName subjectAltName whose text equals the address octets",
          "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", SubjectAltName{GEN_DNS, "ABCD"});

  REQUIRE_FALSE(has_ip_san(cert, printable_v4));
  X509_free(cert);
}

TEST_CASE("has_ip_san matches an IPv6 iPAddress subjectAltName with the same octets", "[libts][X509HostnameValidator]")
{
  X509 *cert = make_cert("unrelated.example", SubjectAltName{GEN_IPADD, loopback_v6});

  REQUIRE(has_ip_san(cert, loopback_v6));
  X509_free(cert);
}

namespace
{
X509 *
make_cert(char const *cn, std::optional<SubjectAltName> san)
{
  EVP_PKEY *key  = make_key();
  X509     *cert = X509_new();
  REQUIRE(cert != nullptr);

  // X509_new does not document the initial serial number or validity, so set them explicitly.
  REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) == 1);
  REQUIRE(X509_gmtime_adj(X509_getm_notBefore(cert), -60) != nullptr);
  REQUIRE(X509_gmtime_adj(X509_getm_notAfter(cert), 3600) != nullptr);
  REQUIRE(X509_set_pubkey(cert, key) == 1);
  set_subject_and_issuer(cert, cn);
  if (san) {
    add_subject_alt_name(cert, *san);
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
add_subject_alt_name(X509 *cert, SubjectAltName const &san)
{
  ASN1_STRING *value = san.type == GEN_IPADD ? ASN1_OCTET_STRING_new() : ASN1_IA5STRING_new();
  REQUIRE(value != nullptr);
  REQUIRE(ASN1_STRING_set(value, san.value.data(), static_cast<int>(san.value.size())) == 1);

  GENERAL_NAME *name = GENERAL_NAME_new();
  REQUIRE(name != nullptr);
  GENERAL_NAME_set0_value(name, san.type, value);

  GENERAL_NAMES *names = GENERAL_NAMES_new();
  REQUIRE(names != nullptr);
  REQUIRE(sk_GENERAL_NAME_push(names, name) > 0);
  REQUIRE(X509_add1_ext_i2d(cert, NID_subject_alt_name, names, 0, X509V3_ADD_DEFAULT) == 1);
  GENERAL_NAMES_free(names);
}
} // namespace
