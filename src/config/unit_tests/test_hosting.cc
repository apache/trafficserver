/** @file

  Unit tests for hosting.yaml and legacy hosting.config parsing and marshalling.

  @par License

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

#include "config/hosting.h"

#include <string>
#include <vector>

#include "config_test_temp_file.h"

#include <catch2/catch_test_macros.hpp>

using namespace config;

namespace
{

using config::testing::TempFile;

/// Joins every annotation so a failed REQUIRE shows what the parser reported.
std::string
errata_text(swoc::Errata const &errata)
{
  std::string text;

  for (auto const &annotation : errata) {
    if (!text.empty()) {
      text += "; ";
    }
    text += std::string{annotation.text()};
  }
  return text;
}

bool
errata_contains(swoc::Errata const &errata, std::string_view needle)
{
  return errata_text(errata).find(needle) != std::string::npos;
}

} // namespace

TEST_CASE("hosting.yaml with a default and rules parses", "[hosting][yaml]")
{
  HostingParser parser;
  auto const    result = parser.parse_content(R"(hosting:
  default:
    volumes: [3, 4]
  rules:
    - domain: mydomain.com
      volumes: [1]
    - hostname: www.myhost.com
      volumes: 2
)");

  INFO(errata_text(result.errata));
  REQUIRE(result.ok());
  CHECK(result.value.has_default);
  CHECK(result.value.default_volumes == std::vector<int>{3, 4});
  REQUIRE(result.value.rules.size() == 2);
  CHECK(result.value.rules[0].match == HostingMatchType::DOMAIN_NAME);
  CHECK(result.value.rules[0].name == "mydomain.com");
  CHECK(result.value.rules[0].volumes == std::vector<int>{1});
  CHECK(result.value.rules[0].line == 5);
  CHECK(result.value.rules[1].match == HostingMatchType::HOST_NAME);
  CHECK(result.value.rules[1].name == "www.myhost.com");
  CHECK(result.value.rules[1].volumes == std::vector<int>{2});
}

TEST_CASE("Empty hosting.yaml documents mean no hosting rules", "[hosting][yaml]")
{
  HostingParser parser;

  for (auto const *content : {"", "# only a comment\n", "hosting:\n", "hosting: {}\n", "hosting:\n  rules: []\n"}) {
    auto const result = parser.parse_content(content);

    INFO("content: " << content << " errata: " << errata_text(result.errata));
    CHECK(result.ok());
    CHECK_FALSE(result.value.has_default);
    CHECK(result.value.rules.empty());
  }
}

TEST_CASE("hosting.yaml rejects malformed rules", "[hosting][yaml]")
{
  struct Case {
    char const *description;
    char const *content;
    char const *expected;
  };

  std::vector<Case> const cases = {
    {"legacy lines",                "hostname=* volume=1\n",                                                                                      "convert hosting"             },
    {"no top-level node",           "cache: {}\n",                                                                                                "top-level 'hosting'"         },
    {"unknown hosting key",         "hosting:\n  bogus: 1\n",                                                                                     "unknown key 'bogus'"         },
    {"rules not a list",            "hosting:\n  rules: {}\n",                                                                                    "must be a list"              },
    {"both hostname and domain",    "hosting:\n  rules:\n    - hostname: a.com\n      domain: a.com\n      volumes: [1]\n",
     "both 'hostname' and 'domain'"                                                                                                                                             },
    {"neither hostname nor domain", "hosting:\n  rules:\n    - volumes: [1]\n",                                                                   "needs 'hostname' or 'domain'"},
    {"missing volumes",             "hosting:\n  rules:\n    - hostname: a.com\n",                                                                "needs 'volumes'"             },
    {"empty volumes",               "hosting:\n  rules:\n    - hostname: a.com\n      volumes: []\n",                                             "lists no volumes"            },
    {"volume out of range",         "hosting:\n  rules:\n    - hostname: a.com\n      volumes: [256]\n",                                          "out of range"                },
    {"non-integer volume",          "hosting:\n  rules:\n    - hostname: a.com\n      volumes: [one]\n",                                          "must be integers"            },
    {"repeated volume",             "hosting:\n  rules:\n    - hostname: a.com\n      volumes: [1, 1]\n",                                         "more than once"              },
    {"wildcard rule",               "hosting:\n  rules:\n    - hostname: \"*\"\n      volumes: [1]\n",                                            "hosting.default"             },
    {"duplicate host",              "hosting:\n  rules:\n    - hostname: a.com\n      volumes: [1]\n    - hostname: A.com\n      volumes: [2]\n",
     "duplicate hostname 'A.com' at line 5"                                                                                                                                     },
    {"default without volumes",     "hosting:\n  default: {}\n",                                                                                  "needs 'volumes'"             },
    {"unknown rule key",            "hosting:\n  rules:\n    - hostname: a.com\n      volume: [1]\n",                                             "unknown key 'volume'"        },
    {"YAML syntax error",           "hosting:\n  rules:\n    - hostname: *\n",                                                                    "YAML error"                  },
  };

  HostingParser parser;

  for (auto const &c : cases) {
    auto const result = parser.parse_content(c.content);

    INFO(c.description << ": " << errata_text(result.errata));
    CHECK_FALSE(result.ok());
    CHECK(errata_contains(result.errata, c.expected));
  }
}

TEST_CASE("A domain and a hostname with the same name are distinct rules", "[hosting][yaml]")
{
  HostingParser parser;
  auto const    result = parser.parse_content(R"(hosting:
  rules:
    - domain: example.com
      volumes: [1]
    - hostname: example.com
      volumes: [2]
)");

  INFO(errata_text(result.errata));
  CHECK(result.ok());
  CHECK(result.value.rules.size() == 2);
}

TEST_CASE("Legacy hosting.config parses", "[hosting][legacy]")
{
  HostingParser parser;
  auto const    result = parser.parse_legacy_content(R"(# Comment
domain=mydomain.com volume=1

  hostname=www.myhost.com   volume=2
hostname=* volume=3,4
HOSTNAME="quoted.example.com" Volume=5
)");

  INFO(errata_text(result.errata));
  REQUIRE(result.ok());
  CHECK(result.value.has_default);
  CHECK(result.value.default_volumes == std::vector<int>{3, 4});
  REQUIRE(result.value.rules.size() == 3);
  CHECK(result.value.rules[0].match == HostingMatchType::DOMAIN_NAME);
  CHECK(result.value.rules[0].name == "mydomain.com");
  CHECK(result.value.rules[0].line == 2);
  CHECK(result.value.rules[1].name == "www.myhost.com");
  CHECK(result.value.rules[1].volumes == std::vector<int>{2});
  CHECK(result.value.rules[2].name == "quoted.example.com");
  CHECK(result.value.rules[2].volumes == std::vector<int>{5});
}

TEST_CASE("Legacy hosting.config errors name the line", "[hosting][legacy]")
{
  struct Case {
    char const *content;
    char const *expected;
  };

  std::vector<Case> const cases = {
    {"hostname=a.com\n",                                   "missing 'volume' at line 1"              },
    {"volume=1\n",                                         "missing 'hostname' or 'domain' at line 1"},
    {"\nhostname=a.com volume=1,\n",                       "at line 2"                               },
    {"hostname=a.com volume=x\n",                          "'x' is not a volume id"                  },
    {"hostname=a.com volume=0\n",                          "out of range"                            },
    {"hostname=a.com scheme=http volume=1\n",              "unknown key 'scheme' at line 1"          },
    {"hostname=a.com domain=b.com volume=1\n",             "more than one"                           },
    {"hostname=a.com volume=1\nhostname=a.com volume=2\n", "duplicate hostname 'a.com' at line 2"    },
    {"hostname=* volume=1\ndomain=* volume=2\n",           "more than once at line 2"                },
    {"hostname volume=1\n",                                "expected key=value"                      },
  };

  HostingParser parser;

  for (auto const &c : cases) {
    auto const result = parser.parse_legacy_content(c.content);

    INFO(c.content << ": " << errata_text(result.errata));
    CHECK_FALSE(result.ok());
    CHECK(errata_contains(result.errata, c.expected));
  }
}

TEST_CASE("parse() picks the format from the file extension", "[hosting]")
{
  HostingParser parser;

  SECTION("hosting.config is legacy")
  {
    TempFile   file("hosting.config", "hostname=* volume=1\n");
    auto const result = parser.parse(file.path());

    INFO(errata_text(result.errata));
    CHECK(result.ok());
    CHECK(result.value.default_volumes == std::vector<int>{1});
  }

  SECTION("hosting.yaml is YAML")
  {
    TempFile   file("hosting.yaml", "hosting:\n  default:\n    volumes: [1]\n");
    auto const result = parser.parse(file.path());

    INFO(errata_text(result.errata));
    CHECK(result.ok());
    CHECK(result.value.default_volumes == std::vector<int>{1});
  }

  SECTION("a missing file is reported as such")
  {
    auto const result = parser.parse("/nonexistent/hosting.yaml");

    CHECK_FALSE(result.ok());
    CHECK(result.file_not_found);
  }
}

TEST_CASE("Converting legacy hosting.config round-trips through hosting.yaml", "[hosting][marshal]")
{
  HostingParser     parser;
  HostingMarshaller marshaller;
  auto const        legacy = parser.parse_legacy_content("domain=mydomain.com volume=1\n"
                                                                "hostname=www.myhost.com volume=2\n"
                                                                "hostname=* volume=3,4\n");

  REQUIRE(legacy.ok());

  std::string const yaml       = marshaller.to_yaml(legacy.value);
  auto const        round_trip = parser.parse_content(yaml);

  INFO(yaml << "\n" << errata_text(round_trip.errata));
  REQUIRE(round_trip.ok());
  CHECK(round_trip.value.has_default);
  CHECK(round_trip.value.default_volumes == legacy.value.default_volumes);
  REQUIRE(round_trip.value.rules.size() == legacy.value.rules.size());
  for (std::size_t i = 0; i < legacy.value.rules.size(); ++i) {
    CHECK(round_trip.value.rules[i].match == legacy.value.rules[i].match);
    CHECK(round_trip.value.rules[i].name == legacy.value.rules[i].name);
    CHECK(round_trip.value.rules[i].volumes == legacy.value.rules[i].volumes);
  }
}

TEST_CASE("An empty configuration marshals to a valid hosting.yaml", "[hosting][marshal]")
{
  HostingParser     parser;
  HostingMarshaller marshaller;
  std::string const yaml   = marshaller.to_yaml(HostingConfig{});
  auto const        result = parser.parse_content(yaml);

  INFO(yaml);
  CHECK(result.ok());
  CHECK_FALSE(result.value.has_default);
  CHECK(result.value.rules.empty());
}

TEST_CASE("parse_volume_list accepts the remap @volume= form", "[hosting]")
{
  CHECK(parse_volume_list("1").value == std::vector<int>{1});
  CHECK(parse_volume_list(" 1, 2 ,3 ").value == std::vector<int>{1, 2, 3});
  CHECK_FALSE(parse_volume_list("").ok());
  CHECK_FALSE(parse_volume_list("1,,2").ok());
  CHECK_FALSE(parse_volume_list("1,").ok());
  CHECK_FALSE(parse_volume_list("08x").ok());
  CHECK_FALSE(parse_volume_list("300").ok());
}
