/** @file

  Unit tests for body_factory.yaml configuration parsing.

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

#include "config/body_factory.h"

#include "config_test_temp_file.h"
#include "tsutil/ts_diag_levels.h"

#include <catch2/catch_test_macros.hpp>

using config::BodyFactoryConfig;
using config::BodyFactoryParser;
using config::ConfigResult;
using config::testing::TempFile;

namespace
{

ConfigResult<BodyFactoryConfig>
parse_file_content(std::string const &content, std::string const &filename = "body_factory.yaml")
{
  TempFile          tf(filename, content);
  BodyFactoryParser parser;
  return parser.parse(tf.path());
}

} // namespace

TEST_CASE("BodyFactoryParser parses full YAML mapping", "[body_factory][parser][yaml]")
{
  static constexpr char YAML[] = R"(body_factory:
  content_language: ko-KR
  content_charset: iso-2022-kr
  content_type: text/plain; charset=iso-2022-kr
)";

  auto result = parse_file_content(YAML);
  REQUIRE(result.ok());
  REQUIRE(result.value.content_language.has_value());
  REQUIRE(result.value.content_charset.has_value());
  REQUIRE(result.value.content_type.has_value());
  CHECK(result.value.content_language.value() == "ko-KR");
  CHECK(result.value.content_charset.value() == "iso-2022-kr");
  CHECK(result.value.content_type.value() == "text/plain; charset=iso-2022-kr");
}

TEST_CASE("BodyFactoryParser handles empty inputs and unset keys", "[body_factory][parser][defaults]")
{
  SECTION("Empty file")
  {
    auto result = parse_file_content("");
    REQUIRE(result.ok());
    CHECK_FALSE(result.value.content_language.has_value());
    CHECK_FALSE(result.value.content_charset.has_value());
    CHECK_FALSE(result.value.content_type.has_value());
  }

  SECTION("Comments only")
  {
    auto result = parse_file_content("# comment\n# another comment\n");
    REQUIRE(result.ok());
    CHECK_FALSE(result.value.content_language.has_value());
    CHECK_FALSE(result.value.content_charset.has_value());
    CHECK_FALSE(result.value.content_type.has_value());
  }

  SECTION("Empty body_factory mapping")
  {
    auto result = parse_file_content("body_factory:\n");
    REQUIRE(result.ok());
    CHECK_FALSE(result.value.content_language.has_value());
    CHECK_FALSE(result.value.content_charset.has_value());
    CHECK_FALSE(result.value.content_type.has_value());
  }

  SECTION("Keys with null or empty values count as unset")
  {
    static constexpr char YAML[] = R"(body_factory:
  content_language:
  content_charset: null
  content_type: ""
)";
    auto                  result = parse_file_content(YAML);
    REQUIRE(result.ok());
    CHECK_FALSE(result.value.content_language.has_value());
    CHECK_FALSE(result.value.content_charset.has_value());
    CHECK_FALSE(result.value.content_type.has_value());
  }
}

TEST_CASE("BodyFactoryParser warns on unknown and wrong-case keys", "[body_factory][parser][warning]")
{
  auto const saved_failure       = swoc::Errata::FAILURE_SEVERITY;
  swoc::Errata::FAILURE_SEVERITY = swoc::Errata::Severity{static_cast<swoc::Errata::severity_type>(DL_Warning)};

  static constexpr char YAML[] = R"(body_factory:
  Content-Language: fr
  content_langauge: en-GB
  content_charset: utf-8
)";

  auto       result              = parse_file_content(YAML, "warn_bf.yaml");
  bool const ok                  = result.ok();
  swoc::Errata::FAILURE_SEVERITY = saved_failure;

  CHECK(ok);
  CHECK_FALSE(result.value.content_language.has_value());
  REQUIRE(result.value.content_charset.has_value());
  CHECK(result.value.content_charset.value() == "utf-8");
  REQUIRE_FALSE(result.errata.empty());

  std::string text;
  for (auto const &note : result.errata) {
    text += note.text();
    text += '\n';
  }
  CHECK(text.find("Content-Language") != std::string::npos);
  CHECK(text.find("content_langauge") != std::string::npos);
  CHECK(text.find("warn_bf.yaml") != std::string::npos);
}

TEST_CASE("BodyFactoryParser rejects malformed inputs and reports filename", "[body_factory][parser][error]")
{
  SECTION("Missing body_factory key in non-empty file")
  {
    auto result = parse_file_content("content_language: en\n", "missing_top.yaml");
    CHECK_FALSE(result.ok());
    REQUIRE_FALSE(result.errata.empty());
    CHECK(std::string(result.errata.front().text()).find("missing_top.yaml") != std::string::npos);
  }

  SECTION("Non-map body_factory value")
  {
    auto result = parse_file_content("body_factory:\n  - en\n", "not_map.yaml");
    CHECK_FALSE(result.ok());
    REQUIRE_FALSE(result.errata.empty());
    CHECK(std::string(result.errata.front().text()).find("not_map.yaml") != std::string::npos);
  }

  SECTION("Non-scalar field value")
  {
    auto result = parse_file_content("body_factory:\n  content_language:\n    - en\n    - fr\n", "non_scalar.yaml");
    CHECK_FALSE(result.ok());
    REQUIRE_FALSE(result.errata.empty());
    std::string const err_text{result.errata.front().text()};
    CHECK(err_text.find("non_scalar.yaml") != std::string::npos);
    CHECK(err_text.find("content_language") != std::string::npos);
  }

  SECTION("YAML parse error")
  {
    auto result = parse_file_content("body_factory: [unclosed", "bad_syntax.yaml");
    CHECK_FALSE(result.ok());
    REQUIRE_FALSE(result.errata.empty());
    CHECK(std::string(result.errata.front().text()).find("bad_syntax.yaml") != std::string::npos);
  }

  SECTION("Missing file")
  {
    BodyFactoryParser parser;
    auto              result = parser.parse("/nonexistent/path/body_factory.yaml");
    CHECK_FALSE(result.ok());
    CHECK(result.file_not_found);
  }
}
