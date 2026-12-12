/** @file

  Unit tests for the plugin log address marshaling API.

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

#include "ts/ts.h"
#include "proxy/logging/LogField.h"
#include "tscore/ink_inet.h"

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <string>
#include <string_view>
#include <vector>

TEST_CASE("TSLogAddrMarshal stores a unix socket path as a terminated string", "[api][log]")
{
  sockaddr_un sun;
  memset(&sun, 0, sizeof(sun));
  sun.sun_family = AF_UNIX;
  auto       *sa = reinterpret_cast<sockaddr *>(&sun);
  std::string expected;

  SECTION("a path that fills sun_path")
  {
    // A kernel sockaddr_un may fill sun_path with no terminator, and the marshaled path must still be a C string.
    memset(sun.sun_path, 'z', TS_UNIX_SIZE);
    expected.assign(TS_UNIX_SIZE - 1, 'z');
  }
  SECTION("a shorter path")
  {
    strcpy(sun.sun_path, "/run/ats/client.sock");
    expected = "/run/ats/client.sock";
  }

  std::vector<char> marshalled(TSLogAddrMarshal(nullptr, sa));
  REQUIRE(TSLogAddrMarshal(marshalled.data(), sa) == static_cast<int>(marshalled.size()));

  auto const *un = reinterpret_cast<LogFieldUn const *>(marshalled.data());
  CHECK(std::string_view(un->_path, strnlen(un->_path, TS_UNIX_SIZE)) == expected);

  char  dest[256];
  char *src                 = marshalled.data();
  auto [read_len, text_len] = TSLogAddrUnmarshal(&src, dest, sizeof(dest));
  CHECK(read_len == static_cast<int>(marshalled.size()));
  REQUIRE(text_len >= 0);
  CHECK(std::string_view(dest, text_len) == expected);
}

TEST_CASE("TSLogAddrUnmarshal reads a stored unix socket path within the field", "[api][log]")
{
  LogFieldIpStorage stored;
  memset(&stored, 0, sizeof(stored));
  stored._un._family = AF_UNIX;
  char *src          = reinterpret_cast<char *>(&stored);

  SECTION("a field that an older writer filled with no terminator")
  {
    memset(stored._un._path, 'z', TS_UNIX_SIZE);

    char dest[256];
    auto [read_len, text_len] = TSLogAddrUnmarshal(&src, dest, sizeof(dest));
    CHECK(read_len == static_cast<int>(sizeof(LogFieldUn)));
    REQUIRE(text_len == static_cast<int>(TS_UNIX_SIZE - 1));
    CHECK(std::string_view(dest, text_len) == std::string(TS_UNIX_SIZE - 1, 'z'));
    CHECK(dest[text_len] == '\0');
  }
  SECTION("a path longer than the destination")
  {
    strcpy(stored._un._path, "/run/ats/client.sock");

    char dest[32];
    memset(dest, 'g', sizeof(dest) - 1);
    dest[sizeof(dest) - 1]    = '\0';
    auto [read_len, text_len] = TSLogAddrUnmarshal(&src, dest, 8);
    CHECK(read_len == -1);
    CHECK(text_len == -1);
    CHECK(dest[8] == 'g');
  }
  SECTION("a path that fills the destination but for its terminator")
  {
    strcpy(stored._un._path, "/run/at");

    char dest[32];
    memset(dest, 'g', sizeof(dest) - 1);
    dest[sizeof(dest) - 1]    = '\0';
    auto [read_len, text_len] = TSLogAddrUnmarshal(&src, dest, 8);
    CHECK(read_len == static_cast<int>(sizeof(LogFieldUn)));
    REQUIRE(text_len == 7);
    CHECK(std::string_view(dest, text_len) == "/run/at");
    CHECK(dest[7] == '\0');
    CHECK(dest[8] == 'g');
  }
  SECTION("a path as long as the destination")
  {
    strcpy(stored._un._path, "/run/ats");

    char dest[32];
    memset(dest, 'g', sizeof(dest) - 1);
    dest[sizeof(dest) - 1]    = '\0';
    auto [read_len, text_len] = TSLogAddrUnmarshal(&src, dest, 8);
    CHECK(read_len == -1);
    CHECK(text_len == -1);
    CHECK(dest[8] == 'g');
  }
}
