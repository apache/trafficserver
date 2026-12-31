/** @file

  Catch based unit tests for TLSECH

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

#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#include "../TLSECH.h"

// The fixtures were generated with OpenSSL 4's `openssl ech`. ech_current.pem, ech_previous.pem
// and ech_other.pem are as generated, with config_ids 0xcb, 0x1f and 0x92. The others are derived:
// ech_no_key.pem is ech_current.pem's ECHCONFIG alone, ech_mismatch.pem pairs ech_current.pem's key
// with ech_other.pem's ECHCONFIG, ech_dup_id.pem is ech_previous.pem with its config_id set to
// ech_current.pem's, ech_partial.pem is ech_current.pem with ech_other.pem's ECHConfig added to its
// list, and ech_two_names.pem is ech_current.pem with a second ECHConfig for the same key and
// config_id but public name alt.example.com.

namespace
{
std::string
fixture(const char *name)
{
  return std::string{_XSTR(LIBINKNET_UNIT_TEST_DIR)} + "/" + name;
}

/// The ECHConfigList in the ECHCONFIG block of the fixture @a name.
std::string
config_list(const char *name)
{
  std::string    list;
  BIO           *bio    = BIO_new_file(fixture(name).c_str(), "r");
  char          *pem    = nullptr;
  char          *header = nullptr;
  unsigned char *data   = nullptr;
  long           len    = 0;

  while (bio != nullptr && PEM_read_bio(bio, &pem, &header, &data, &len)) {
    if (std::string_view{pem} == "ECHCONFIG") {
      list.assign(reinterpret_cast<char const *>(data), static_cast<size_t>(len));
    }
    OPENSSL_free(pem);
    OPENSSL_free(header);
    OPENSSL_free(data);
  }
  BIO_free(bio);
  return list;
}

} // namespace

TEST_CASE("TLSECH parses an ECHConfigList", "[ech]")
{
  std::string const                 list = config_list("ech_current.pem");
  std::vector<TLSECH::ParsedConfig> configs;
  std::string                       error;

  REQUIRE(TLSECH::parse_config_list(list, configs, error));
  REQUIRE(configs.size() == 1);
  CHECK(configs[0].config_id == 0xcb);
  CHECK(configs[0].kem_id == 0x0020);
  CHECK(configs[0].public_key.size() == 32);
  CHECK(configs[0].public_name == "ech.example.com");
  // The whole list minus its two byte length prefix, since it holds one ECHConfig.
  CHECK(configs[0].encoded == std::string_view{list}.substr(2));
}

TEST_CASE("TLSECH refuses a malformed ECHConfigList", "[ech]")
{
  std::string const                 list = config_list("ech_current.pem");
  std::vector<TLSECH::ParsedConfig> configs;
  std::string                       error;

  SECTION("truncated")
  {
    CHECK_FALSE(TLSECH::parse_config_list(std::string_view{list}.substr(0, list.size() - 1), configs, error));
  }
  SECTION("trailing data")
  {
    CHECK_FALSE(TLSECH::parse_config_list(list + '\0', configs, error));
  }
  SECTION("another version")
  {
    std::string other = list;
    other[3]          = '\x0c'; // 0xfe0c
    CHECK_FALSE(TLSECH::parse_config_list(other, configs, error));
  }
  SECTION("empty")
  {
    CHECK_FALSE(TLSECH::parse_config_list(std::string_view{"\x00\x00", 2}, configs, error));
  }
}

TEST_CASE("TLSECH recognizes ech_required in a QUIC connection close", "[ech]")
{
  CHECK(TLSECH::is_quic_ech_required(0x0179));
  CHECK_FALSE(TLSECH::is_quic_ech_required(0x0178)); // another alert
  CHECK_FALSE(TLSECH::is_quic_ech_required(121));    // the bare alert, not a CRYPTO_ERROR
  CHECK_FALSE(TLSECH::is_quic_ech_required(0x0000)); // NO_ERROR
}

#if TS_USE_ECH

namespace
{
bool
has_error(swoc::Errata const &errata)
{
  return errata.has_severity() && errata.severity() >= ERRATA_ERROR;
}

} // namespace

TEST_CASE("TLSECH loads a current and a previous key", "[ech]")
{
  swoc::Errata errata;
  auto         keys = TLSECH::Keys::load({fixture("ech_current.pem"), fixture("ech_previous.pem")}, errata);

  REQUIRE(keys != nullptr);
  CHECK_FALSE(has_error(errata));
  CHECK(keys->public_names() == std::vector<std::string>{"ech.example.com", "ech.example.com"});

  SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
  REQUIRE(ctx != nullptr);
  CHECK(keys->install(ctx));
  SSL_CTX_free(ctx);
}

TEST_CASE("TLSECH loads one key under two public names", "[ech]")
{
  swoc::Errata errata;
  auto         keys = TLSECH::Keys::load({fixture("ech_two_names.pem")}, errata);

  REQUIRE(keys != nullptr);
  CHECK_FALSE(has_error(errata));
  CHECK(keys->public_names() == std::vector<std::string>{"ech.example.com", "alt.example.com"});
}

TEST_CASE("TLSECH loads nothing when unconfigured", "[ech]")
{
  swoc::Errata errata;

  CHECK(TLSECH::Keys::load({}, errata) == nullptr);
  CHECK_FALSE(has_error(errata));
}

TEST_CASE("TLSECH refuses unusable key files", "[ech]")
{
  swoc::Errata errata;

  SECTION("unreadable")
  {
    CHECK(TLSECH::Keys::load({fixture("ech_missing.pem")}, errata) == nullptr);
  }
  SECTION("no private key")
  {
    CHECK(TLSECH::Keys::load({fixture("ech_no_key.pem")}, errata) == nullptr);
  }
  SECTION("ECHConfig of another key")
  {
    CHECK(TLSECH::Keys::load({fixture("ech_mismatch.pem")}, errata) == nullptr);
  }
  SECTION("an ECHConfig of another key beside a matching one")
  {
    // OpenSSL would load the second ECHConfig without a key.
    CHECK(TLSECH::Keys::load({fixture("ech_partial.pem")}, errata) == nullptr);
  }
  SECTION("config_id used twice")
  {
    CHECK(TLSECH::Keys::load({fixture("ech_current.pem"), fixture("ech_dup_id.pem")}, errata) == nullptr);
  }
  CHECK(has_error(errata));
}

#endif // TS_USE_ECH
