/** @file

  Unit tests for cache configuration parsing and marshalling.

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

#include "config/cache.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

using namespace config;

namespace
{

constexpr char LEGACY_CONFIG[] = R"(
# Specific rules precede general rules.
dest_domain=example.com suffix=php action=never-cache
dest_domain=example.com scheme=https revalidate=6h cache-responses-to-cookies=0
url_regex="^https?://example.com/assets/" time=08:00-14:00 action=ignore-no-cache
)";

constexpr char YAML_CONFIG[] = R"(
cache:
  - match:
      dest_domain: example.com
      suffix: php
    action:
      cache: never
  - match:
      dest_domain: example.com
      scheme: https
    action:
      revalidate: 6h
      cache_responses_to_cookies: 0
  - action:
      ignore_client_no_cache: true
)";

} // namespace

TEST_CASE("CacheConfigParser parses legacy cache.config", "[cache][config][legacy]")
{
  CacheConfigParser parser;
  auto              result = parser.parse_legacy_content(LEGACY_CONFIG);

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 3);

  CHECK(result.value[0].match.dest_domain == "example.com");
  CHECK(result.value[0].match.suffix == "php");
  REQUIRE(result.value[0].action.cache);
  CHECK(*result.value[0].action.cache == CacheMode::NEVER);

  CHECK(result.value[1].match.scheme == "https");
  CHECK(result.value[1].action.revalidate == "6h");
  CHECK(result.value[1].action.cache_responses_to_cookies == 0);

  CHECK(result.value[2].match.url_regex == "^https?://example.com/assets/");
  CHECK(result.value[2].match.time == "08:00-14:00");
  CHECK(result.value[2].action.ignore_no_cache == true);
}

TEST_CASE("CacheConfigParser parses cache.yaml", "[cache][config][yaml]")
{
  CacheConfigParser parser;
  auto              result = parser.parse_content(YAML_CONFIG);

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 3);

  CHECK(result.value[0].match.dest_domain == "example.com");
  REQUIRE(result.value[0].action.cache);
  CHECK(*result.value[0].action.cache == CacheMode::NEVER);
  CHECK(result.value[1].action.revalidate == "6h");
  CHECK(result.value[1].action.cache_responses_to_cookies == 0);
  CHECK(result.value[2].match.empty());
  CHECK(result.value[2].action.ignore_client_no_cache == true);
}

TEST_CASE("CacheConfigParser::parse_content reads only YAML", "[cache][config][yaml]")
{
  // traffic_server must not accept legacy rules, whatever the file is called.
  CacheConfigParser parser;
  auto              result = parser.parse_content(LEGACY_CONFIG);

  CHECK_FALSE(result.ok());
}

TEST_CASE("CacheConfigParser converts all legacy fields", "[cache][config][legacy]")
{
  CacheConfigParser parser;
  auto              result =
    parser.parse_legacy_content("DEST_HOST=example.com port=443 scheme=https prefix=/assets suffix=js method=GET time=08:00-14:00 "
                                "src_ip=192.0.2.1 iport=8443 tag=internal internal=FALSE action=STANDARD-CACHE\n"
                                "dest_ip=192.0.2.2 action=ignore-client-no-cache\n"
                                "host_regex=.*[.]example[.]com pin-in-cache=15m\n"
                                "dest_domain=example.net ttl-in-cache=1d2h\n"
                                "url_regex=example[.]org action=ignore-server-no-cache\n"
                                "url=http://example.org/exact action=never-cache\n");

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 6);

  CacheRule const &full = result.value[0];
  CHECK(full.match.dest_host == "example.com");
  CHECK(full.match.port == "443");
  CHECK(full.match.scheme == "https");
  CHECK(full.match.prefix == "/assets");
  CHECK(full.match.suffix == "js");
  CHECK(full.match.method == "GET");
  CHECK(full.match.time == "08:00-14:00");
  CHECK(full.match.src_ip == "192.0.2.1");
  CHECK(full.match.incoming_port == "8443");
  CHECK(full.match.tag == "internal");
  CHECK(full.match.internal == false);
  CHECK(full.action.cache == CacheMode::STANDARD);
  CHECK(result.value[1].action.ignore_client_no_cache == true);
  CHECK(result.value[2].action.pin_in_cache == "15m");
  CHECK(result.value[3].action.ttl_in_cache == "1d2h");
  CHECK(result.value[4].action.ignore_server_no_cache == true);
  CHECK(result.value[5].match.url == "http://example.org/exact");
  CHECK(result.value[5].match.primary_count() == 1);

  auto reparsed = parser.parse_content(CacheConfigMarshaller{}.to_yaml(result.value));

  REQUIRE(reparsed.ok());
  REQUIRE(reparsed.value.size() == 6);
  CHECK(reparsed.value[5].match.url == "http://example.org/exact");
  CHECK(reparsed.value[5].action.cache == CacheMode::NEVER);
}

TEST_CASE("CacheConfigMarshaller round trips legacy rules through YAML", "[cache][config][marshaller]")
{
  CacheConfigParser     parser;
  CacheConfigMarshaller marshaller;
  auto                  legacy = parser.parse_legacy_content(LEGACY_CONFIG);

  REQUIRE(legacy.ok());

  std::string const yaml = marshaller.to_yaml(legacy.value);
  CHECK(yaml.ends_with('\n'));
  CHECK_FALSE(yaml.ends_with("\n\n"));
  CHECK(yaml.find("cache:") != std::string::npos);
  CHECK(yaml.find("cache: never") != std::string::npos);
  CHECK(yaml.find("revalidate: 6h") != std::string::npos);
  CHECK(yaml.find("cache_responses_to_cookies: 0") != std::string::npos);
  CHECK(yaml.find("ignore_no_cache: true") != std::string::npos);

  auto reparsed = parser.parse_content(yaml);
  REQUIRE(reparsed.ok());
  REQUIRE(reparsed.value.size() == legacy.value.size());
  CHECK(reparsed.value[0].match.dest_domain == legacy.value[0].match.dest_domain);
  CHECK(reparsed.value[1].action.revalidate == legacy.value[1].action.revalidate);
  CHECK(reparsed.value[2].match.url_regex == legacy.value[2].match.url_regex);
}

TEST_CASE("CacheConfigMarshaller preserves optional boolean states", "[cache][config][marshaller]")
{
  auto const            value = GENERATE(std::optional<bool>{}, std::optional<bool>{false}, std::optional<bool>{true});
  CacheConfigParser     parser;
  CacheConfigMarshaller marshaller;
  CacheRule             rule;

  rule.match.internal                = value;
  rule.action.revalidate             = "30m";
  rule.action.ignore_no_cache        = value;
  rule.action.ignore_client_no_cache = value;
  rule.action.ignore_server_no_cache = value;

  std::string const yaml = marshaller.to_yaml(CacheConfig{rule});

  if (value.has_value()) {
    CHECK(yaml.find(*value ? "internal: true" : "internal: false") != std::string::npos);
  } else {
    CHECK(yaml.find("internal:") == std::string::npos);
  }

  auto reparsed = parser.parse_content(yaml);

  REQUIRE(reparsed.ok());
  REQUIRE(reparsed.value.size() == 1);
  CHECK(reparsed.value[0].match.internal == value);
  CHECK(reparsed.value[0].match.empty() == !value.has_value());
  CHECK(reparsed.value[0].action.ignore_no_cache == value);
  CHECK(reparsed.value[0].action.ignore_client_no_cache == value);
  CHECK(reparsed.value[0].action.ignore_server_no_cache == value);
}

TEST_CASE("CacheConfigParser permits empty and match-all YAML", "[cache][config][edge]")
{
  CacheConfigParser parser;

  auto empty = parser.parse_content("");
  REQUIRE(empty.ok());
  CHECK(empty.value.empty());

  auto match_all = parser.parse_content(R"(
cache:
  - action:
      revalidate: 30m
)");
  REQUIRE(match_all.ok());
  REQUIRE(match_all.value.size() == 1);
  CHECK(match_all.value[0].match.empty());
}

TEST_CASE("CacheConfigParser rejects invalid rules", "[cache][config][edge]")
{
  CacheConfigParser parser;

  auto multiple_matches = parser.parse_content(R"(
cache:
  - match:
      dest_domain: example.com
      url_regex: example
    action:
      cache: never
)");
  CHECK_FALSE(multiple_matches.ok());

  auto conflicting_actions = parser.parse_content(R"(
cache:
  - match:
      dest_domain: example.com
    action:
      cache: never
      ttl_in_cache: 1h
)");
  CHECK_FALSE(conflicting_actions.ok());

  auto ineffective_action = parser.parse_content(R"(
cache:
  - action:
      ignore_no_cache: false
)");
  CHECK_FALSE(ineffective_action.ok());

  auto duplicate_action = parser.parse_content(R"(
cache:
  - match:
      dest_domain: example.com
    action:
      cache: never
      cache: standard
)");
  CHECK_FALSE(duplicate_action.ok());

  auto invalid_legacy = parser.parse_legacy_content("dest_domain=example.com action=bogus\n");
  CHECK_FALSE(invalid_legacy.ok());

  auto embedded_newline = parser.parse_content(R"(
cache:
  - match:
      dest_host: "example.com\ninjected=true"
    action:
      cache: never
)");
  CHECK_FALSE(embedded_newline.ok());
}

namespace
{
constexpr bool LINE_CONVERTS = true;  ///< The converter accepts the line, as traffic_server did.
constexpr bool LINE_REJECTED = false; ///< The converter rejects the line, as traffic_server did.

struct LegacyLineCase {
  char const *description; ///< What the case exercises.
  char const *line;        ///< The cache.config line.
  bool        is_accepted; ///< Whether the line converts.
};
} // namespace

TEST_CASE("CacheConfigParser converts only the cache.config lines traffic_server read", "[cache][config][legacy]")
{
  auto const test = GENERATE(values<LegacyLineCase>({
    {"plain line",            "dest_domain=example.com action=never-cache",                  LINE_CONVERTS},
    {"double-quoted value",   "dest_domain=\"example.com\" action=never-cache",              LINE_CONVERTS},
    {"trailing whitespace",   "dest_domain=example.com action=never-cache   ",               LINE_CONVERTS},
    {"trailing comment",      "dest_domain=example.com action=never-cache # temp",           LINE_REJECTED},
    {"two destinations",      "dest_domain=example.com dest_host=a.com revalidate=1h",       LINE_REJECTED},
    {"no destination",        "scheme=http action=never-cache",                              LINE_REJECTED},
    {"label without value",   "dest_domain=example.com action=",                             LINE_REJECTED},
    {"unknown scheme",        "dest_domain=example.com scheme=htps action=never-cache",      LINE_REJECTED},
    {"malformed port",        "dest_domain=example.com port=http action=never-cache",        LINE_REJECTED},
    {"descending port range", "dest_domain=example.com port=90-80 action=never-cache",       LINE_REJECTED},
    {"malformed src_ip",      "dest_domain=example.com src_ip=bogus action=never-cache",     LINE_REJECTED},
    {"open time range",       "dest_domain=example.com time=08:00 action=never-cache",       LINE_REJECTED},
    {"out of range time",     "dest_domain=example.com time=08:00-25:00 action=never-cache", LINE_REJECTED},
    {"malformed dest_ip",     "dest_ip=10.0.0.300 action=never-cache",                       LINE_REJECTED},
  }));
  CAPTURE(test.description, test.line);

  CacheConfigParser parser;
  auto const        result = parser.parse_legacy_content(test.line);

  CHECK(result.ok() == test.is_accepted);
  CHECK(result.value.size() == (test.is_accepted ? 1u : 0u));
}

TEST_CASE("CacheConfigParser keeps a single-quoted cache.config value literal", "[cache][config][legacy]")
{
  // traffic_server treats only double quotes as quoting, so the single quotes are part of the domain.
  CacheConfigParser parser;
  auto const        result = parser.parse_legacy_content("dest_domain='example.com' action=never-cache\n");

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].match.dest_domain == "'example.com'");
}

namespace
{
constexpr bool RULE_LOADS    = true;  ///< cache.yaml accepts the rule.
constexpr bool RULE_REJECTED = false; ///< cache.yaml rejects the rule.

struct YamlMatchCase {
  char const *description; ///< What the case exercises.
  char const *key;         ///< The match key.
  char const *value;       ///< The match value.
  bool        is_accepted; ///< Whether the rule loads.
};
} // namespace

TEST_CASE("CacheConfigParser checks cache.yaml match values", "[cache][config][yaml]")
{
  auto const test = GENERATE(values<YamlMatchCase>({
    {"known scheme",          "scheme",        "https",             RULE_LOADS   },
    {"scheme in upper case",  "scheme",        "HTTP",              RULE_LOADS   },
    {"unknown scheme",        "scheme",        "htps",              RULE_REJECTED},
    {"port",                  "port",          "443",               RULE_LOADS   },
    {"port range",            "port",          "80-90",             RULE_LOADS   },
    {"descending port range", "port",          "90-80",             RULE_REJECTED},
    {"port out of range",     "port",          "70000",             RULE_REJECTED},
    {"incoming port",         "incoming_port", "8080",              RULE_LOADS   },
    {"named incoming port",   "incoming_port", "http",              RULE_REJECTED},
    {"src_ip range",          "src_ip",        "10.0.0.0/8",        RULE_LOADS   },
    {"malformed src_ip",      "src_ip",        "bogus",             RULE_REJECTED},
    {"time range",            "time",          "08:00-17:30:15",    RULE_LOADS   },
    {"time without an end",   "time",          "08:00",             RULE_REJECTED},
    {"three times",           "time",          "08:00-09:00-10:00", RULE_REJECTED},
  }));
  CAPTURE(test.description, test.key, test.value);

  std::string const yaml = std::string{"cache:\n  - match:\n      dest_domain: example.com\n      "} + test.key + ": \"" +
                           test.value + "\"\n    action:\n      cache: never\n";
  CacheConfigParser parser;
  auto const        result = parser.parse_content(yaml);

  CHECK(result.ok() == test.is_accepted);
}

TEST_CASE("CacheConfigParser rejects an explicit false that ignore_no_cache overrides", "[cache][config][yaml]")
{
  auto const key = GENERATE("ignore_client_no_cache", "ignore_server_no_cache");
  CAPTURE(key);

  std::string const yaml = std::string{"cache:\n  - action:\n      ignore_no_cache: true\n      "} + key + ": false\n";
  CacheConfigParser parser;

  CHECK_FALSE(parser.parse_content(yaml).ok());
}

TEST_CASE("CacheConfigParser combines cache.config lines with the same match fields", "[cache][config][legacy]")
{
  CacheConfigParser parser;

  SECTION("directives of different kinds combine into one rule")
  {
    auto const result = parser.parse_legacy_content("dest_domain=example.com revalidate=1h\n"
                                                    "dest_domain=example.org action=never-cache\n"
                                                    "dest_domain=example.com action=ignore-no-cache\n");

    REQUIRE(result.ok());
    REQUIRE(result.value.size() == 2);
    CHECK(result.value[0].match.dest_domain == "example.com");
    CHECK(result.value[0].action.revalidate == "1h");
    CHECK(result.value[0].action.ignore_no_cache == true);
    CHECK(result.value[1].match.dest_domain == "example.org");
  }

  SECTION("a later directive of the same kind wins")
  {
    auto const result = parser.parse_legacy_content("dest_domain=example.com revalidate=1h\n"
                                                    "dest_domain=example.com revalidate=2h\n");

    REQUIRE(result.ok());
    REQUIRE(result.value.size() == 1);
    CHECK(result.value[0].action.revalidate == "2h");
  }

  SECTION("ttl-in-cache overrides never-cache")
  {
    auto const result = parser.parse_legacy_content("dest_domain=example.com ttl-in-cache=1d\n"
                                                    "dest_domain=example.com action=never-cache\n");

    REQUIRE(result.ok());
    REQUIRE(result.value.size() == 1);
    CHECK_FALSE(result.value[0].action.cache.has_value());
    CHECK(result.value[0].action.ttl_in_cache == "1d");
    CHECK(parser.parse_content(CacheConfigMarshaller{}.to_yaml(result.value)).ok());
  }

  SECTION("different modifiers keep separate rules")
  {
    auto const result = parser.parse_legacy_content("dest_domain=example.com scheme=https revalidate=1h\n"
                                                    "dest_domain=example.com action=never-cache\n");

    REQUIRE(result.ok());
    CHECK(result.value.size() == 2);
  }

  SECTION("the later line of an identical dest_ip range replaces the earlier one")
  {
    auto const result = parser.parse_legacy_content("dest_ip=10.0.0.5 revalidate=1h\n"
                                                    "dest_ip=10.0.0.5 action=never-cache\n");

    REQUIRE(result.ok());
    REQUIRE(result.value.size() == 1);
    CHECK_FALSE(result.value[0].action.revalidate.has_value());
    CHECK(result.value[0].action.cache == CacheMode::NEVER);
  }

  SECTION("a repeated url is not combined")
  {
    auto const result = parser.parse_legacy_content("url=http://example.com/a revalidate=1h\n"
                                                    "url=http://example.com/a action=never-cache\n");

    REQUIRE(result.ok());
    CHECK(result.value.size() == 2);
  }
}
