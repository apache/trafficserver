/** @file

  Unit tests for ControlMatcher.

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

#include "proxy/CacheControl.h"
#include "proxy/ControlMatcher.h"
#include "proxy/hdrs/HTTP.h"
#include "tscore/MatcherUtils.h"
#include "tscore/ink_inet.h"
#include "tscore/ink_memory.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <string>
#include <string_view>

namespace
{
class TestRequestData : public HttpRequestData
{
public:
  explicit TestRequestData(std::string_view url) : _url(url) {}

  char *
  get_string() override
  {
    return ats_strndup(_url.data(), _url.size());
  }

private:
  std::string_view _url;
};

void
parse_line(char *text, matcher_line &line, int line_number)
{
  REQUIRE(parseConfigLine(text, &line, &http_dest_tags) == nullptr);
  line.line_num = line_number;
}
} // namespace

TEST_CASE("UrlMatcher inserts and matches exact URLs", "[ControlMatcher]")
{
  UrlMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.config"};
  char                                               config[] = "url=http://example.com/exact action=never-cache";
  matcher_line                                       line;

  matcher.AllocateSpace(1);
  parse_line(config, line, 1);

  Result result = matcher.NewEntry(&line);

  REQUIRE_FALSE(result.failed());
  REQUIRE(matcher.num_el == 1);

  TestRequestData    exact_request{"http://example.com/exact"};
  CacheControlResult exact_result;

  matcher.Match(&exact_request, &exact_result);
  CHECK(exact_result.never_cache);

  TestRequestData    other_request{"http://example.com/other"};
  CacheControlResult other_result;

  matcher.Match(&other_request, &other_result);
  CHECK_FALSE(other_result.never_cache);
}

TEST_CASE("UrlMatcher does not insert invalid records", "[ControlMatcher]")
{
  UrlMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.config"};
  char                                               config[] = "url=http://example.com/exact action=invalid";
  matcher_line                                       line;

  matcher.AllocateSpace(1);
  parse_line(config, line, 1);
  line.config_file_path = "/etc/trafficserver/cache.config";

  Result result = matcher.NewEntry(&line);

  CHECK(result.failed());
  CHECK(std::string_view{result.message()}.find("/etc/trafficserver/cache.config") != std::string_view::npos);
  CHECK(matcher.num_el == 0);
}

TEST_CASE("UrlMatcher rejects duplicate URLs", "[ControlMatcher]")
{
  UrlMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.config"};
  char                                               first_config[]  = "url=http://example.com/exact action=never-cache";
  char                                               second_config[] = "url=http://example.com/exact action=standard-cache";
  matcher_line                                       first_line;
  matcher_line                                       second_line;

  matcher.AllocateSpace(2);
  parse_line(first_config, first_line, 1);
  parse_line(second_config, second_line, 2);

  Result first_result  = matcher.NewEntry(&first_line);
  Result second_result = matcher.NewEntry(&second_line);

  CHECK_FALSE(first_result.failed());
  CHECK(second_result.failed());
  CHECK(matcher.num_el == 1);
}

TEST_CASE("RegexMatcher rejects a bad pattern at a reused slot", "[ControlMatcher]")
{
  RegexMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.config"};
  // The first line compiles its regex and then fails to initialize its record, which
  // leaves num_el where it was, so the next line lands on the same slot with that
  // pattern still in it.
  char         first_config[]  = "url_regex=^http://example.com/good action=invalid";
  char         second_config[] = "url_regex=^http://example.com/(unterminated action=never-cache";
  matcher_line first_line;
  matcher_line second_line;

  matcher.AllocateSpace(2);
  parse_line(first_config, first_line, 1);
  parse_line(second_config, second_line, 2);

  CHECK(matcher.NewEntry(&first_line).failed());

  // The second line's own pattern does not compile, so it must be rejected rather than
  // inherit the pattern left in the slot.
  CHECK(matcher.NewEntry(&second_line).failed());
  CHECK(matcher.num_el == 0);

  // And the inherited pattern must not match anything.
  TestRequestData    request{"http://example.com/good"};
  CacheControlResult result;

  matcher.Match(&request, &result);
  CHECK_FALSE(result.never_cache);
}

namespace
{
constexpr bool INTERNAL_REQUEST = true; ///< The request is an internal transaction, such as a plugin's.

struct InternalCase {
  char const *description;         ///< What the case exercises.
  bool        is_internal_rule;    ///< The rule's @c internal value.
  bool        is_internal_request; ///< Whether the request is internal.
  bool        is_never_cache;      ///< Whether the rule applies, making the response never-cache.
};
} // namespace

TEST_CASE("Yaml cache rules distinguish internal and external requests", "[ControlMatcher]")
{
  auto const test = GENERATE(values<InternalCase>({
    {"external rule, external request", !INTERNAL_REQUEST, !INTERNAL_REQUEST, true },
    {"external rule, internal request", !INTERNAL_REQUEST, INTERNAL_REQUEST,  false},
    {"internal rule, external request", INTERNAL_REQUEST,  !INTERNAL_REQUEST, false},
    {"internal rule, internal request", INTERNAL_REQUEST,  INTERNAL_REQUEST,  true },
  }));
  CAPTURE(test.description);

  UrlMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.yaml"};
  std::string config = std::string{"url=http://example.com/exact internal="} + (test.is_internal_rule ? "true" : "false") +
                       " yaml_rule=true yaml_cache=never";
  matcher_line line;

  matcher.AllocateSpace(1);
  parse_line(config.data(), line, 1);

  Result result = matcher.NewEntry(&line);

  REQUIRE_FALSE(result.failed());

  TestRequestData    request{"http://example.com/exact"};
  HTTPHdr            request_header;
  CacheControlResult cache_result;

  request.hdr          = &request_header;
  request.internal_txn = test.is_internal_request;
  matcher.Match(&request, &cache_result);
  CHECK(cache_result.never_cache == test.is_never_cache);
}

namespace
{
using CacheControlTable = ControlMatcher<CacheControlRecord, CacheControlResult>;

constexpr int LEGACY_TABLE_FLAGS = ALLOW_URL_TABLE | ALLOW_IP_TABLE | DONT_BUILD_TABLE;
constexpr int YAML_TABLE_FLAGS   = LEGACY_TABLE_FLAGS | KEEP_ALL_CANDIDATES;

/// Builds a cache control table from matcher lines, as cache.config or cache.yaml loading would.
void
build_table(CacheControlTable &table, std::string config)
{
  table.BuildTableFromString(config.data());
}

/// Looks up the cache control result for a request to @a url at @a dest_ip.
CacheControlResult
match(CacheControlTable const &table, std::string_view url, char const *dest_ip, bool internal = false)
{
  TestRequestData    request{url};
  HTTPHdr            request_header;
  CacheControlResult result;

  request.hdr          = &request_header;
  request.internal_txn = internal;
  REQUIRE(ats_ip_pton(dest_ip, &request.dest_ip) == 0);
  table.Match(&request, &result);
  return result;
}
} // namespace

TEST_CASE("Yaml cache rules with the same url apply the first match", "[ControlMatcher]")
{
  CacheControlTable table{"proxy.config.cache.control.filename", "CacheControl", &http_dest_tags, YAML_TABLE_FLAGS};

  build_table(table, "url=http://example.com/exact internal=true yaml_rule=true yaml_cache=never\n"
                     "url=http://example.com/exact yaml_rule=true yaml_revalidate=1h\n"
                     "url=http://example.com/exact yaml_rule=true yaml_pin_in_cache=2h\n");

  auto const internal_result = match(table, "http://example.com/exact", "10.0.0.1", true);
  CHECK(internal_result.never_cache);
  CHECK(internal_result.revalidate_after == CC_UNSET_TIME);
  CHECK(internal_result.matched_rule_line == 1);

  auto const external_result = match(table, "http://example.com/exact", "10.0.0.1");
  CHECK_FALSE(external_result.never_cache);
  CHECK(external_result.revalidate_after == 3600);
  CHECK(external_result.pin_in_cache_for == CC_UNSET_TIME);
  CHECK(external_result.matched_rule_line == 2);
}

TEST_CASE("Legacy cache rules reject a repeated url", "[ControlMatcher]")
{
  CacheControlTable table{"proxy.config.cache.control.filename", "CacheControl", &http_dest_tags, LEGACY_TABLE_FLAGS};

  build_table(table, "url=http://example.com/exact internal=true action=never-cache\n"
                     "url=http://example.com/exact revalidate=1h\n");

  auto const external_result = match(table, "http://example.com/exact", "10.0.0.1");
  CHECK_FALSE(external_result.never_cache);
  CHECK(external_result.revalidate_after == CC_UNSET_TIME);
}

TEST_CASE("Yaml cache rules with overlapping dest_ip ranges apply the first match", "[ControlMatcher]")
{
  CacheControlTable table{"proxy.config.cache.control.filename", "CacheControl", &http_dest_tags, YAML_TABLE_FLAGS};

  SECTION("specific range before general range")
  {
    build_table(table, "dest_ip=10.0.0.5 yaml_rule=true yaml_cache=never\n"
                       "dest_ip=10.0.0.0-10.0.0.255 yaml_rule=true yaml_revalidate=1h\n");

    auto const specific_result = match(table, "http://example.com/", "10.0.0.5");
    CHECK(specific_result.never_cache);
    CHECK(specific_result.revalidate_after == CC_UNSET_TIME);
    CHECK(specific_result.matched_rule_line == 1);

    auto const general_result = match(table, "http://example.com/", "10.0.0.9");
    CHECK_FALSE(general_result.never_cache);
    CHECK(general_result.revalidate_after == 3600);
    CHECK(general_result.matched_rule_line == 2);
  }

  SECTION("general range before specific range")
  {
    build_table(table, "dest_ip=10.0.0.0-10.0.0.255 yaml_rule=true yaml_revalidate=1h\n"
                       "dest_ip=10.0.0.5 yaml_rule=true yaml_cache=never\n");

    auto const specific_result = match(table, "http://example.com/", "10.0.0.5");
    CHECK_FALSE(specific_result.never_cache);
    CHECK(specific_result.revalidate_after == 3600);
    CHECK(specific_result.matched_rule_line == 1);
  }

  SECTION("an earlier rule that does not match the request leaves the later rule")
  {
    build_table(table, "dest_ip=10.0.0.5 internal=true yaml_rule=true yaml_cache=never\n"
                       "dest_ip=10.0.0.0-10.0.0.255 yaml_rule=true yaml_revalidate=1h\n");

    auto const external_result = match(table, "http://example.com/", "10.0.0.5");
    CHECK_FALSE(external_result.never_cache);
    CHECK(external_result.revalidate_after == 3600);
    CHECK(external_result.matched_rule_line == 2);

    auto const internal_result = match(table, "http://example.com/", "10.0.0.5", true);
    CHECK(internal_result.never_cache);
    CHECK(internal_result.matched_rule_line == 1);
  }
}

TEST_CASE("Legacy cache rules with overlapping dest_ip ranges use the later range", "[ControlMatcher]")
{
  CacheControlTable table{"proxy.config.cache.control.filename", "CacheControl", &http_dest_tags, LEGACY_TABLE_FLAGS};

  build_table(table, "dest_ip=10.0.0.5 action=never-cache\n"
                     "dest_ip=10.0.0.0-10.0.0.255 revalidate=1h\n");

  auto const result = match(table, "http://example.com/", "10.0.0.5");
  CHECK_FALSE(result.never_cache);
  CHECK(result.revalidate_after == 3600);
}

TEST_CASE("A table build counts the rules it rejects", "[ControlMatcher]")
{
  CacheControlTable table{"proxy.config.cache.control.filename", "CacheControl", &http_dest_tags, YAML_TABLE_FLAGS};

  build_table(table, "url=http://example.com/a port=http yaml_rule=true yaml_cache=never\n"
                     "url=http://example.com/a yaml_rule=true yaml_ttl_in_cache=1d\n");

  CHECK(table.m_numRejectedEntries == 1);

  build_table(table, "url=http://example.com/a yaml_rule=true yaml_ttl_in_cache=1d\n");

  CHECK(table.m_numRejectedEntries == 0);
}

TEST_CASE("Legacy cache rules reject the generated yaml_rule label", "[ControlMatcher]")
{
  UrlMatcher<CacheControlRecord, CacheControlResult> matcher{"CacheControl", "cache.config"};
  char                                               config[] = "url=http://example.com/exact yaml_rule=true yaml_cache=never";
  matcher_line                                       line;

  matcher.AllocateSpace(1);
  parse_line(config, line, 1);
  line.config_file_path = "/etc/trafficserver/cache.config";

  Result result = matcher.NewEntry(&line);

  CHECK(result.failed());
  CHECK(matcher.num_el == 0);
}
