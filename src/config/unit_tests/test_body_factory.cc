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
#include "tsutil/ts_errata.h"

#include "config_test_temp_file.h"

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

std::string
collect_errata(swoc::Errata const &errata)
{
  std::string text;
  for (auto const &note : errata) {
    text += note.text();
    text += '\n';
  }
  return text;
}

void
check_rejected(ConfigResult<BodyFactoryConfig> const &result)
{
  CHECK_FALSE(result.ok());
  CHECK(result.errata.severity() >= ERRATA_WARN);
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

  auto tab_result = parse_file_content("body_factory:\n  content_type: \"text/html;\\tcharset=utf-8\"\n", "tab.yaml");
  REQUIRE(tab_result.ok());
  REQUIRE(tab_result.value.content_type.has_value());
  CHECK(tab_result.value.content_type.value() == "text/html;\tcharset=utf-8");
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
  static constexpr char YAML[] = R"(body_factory:
  Content-Language: fr
  content_langauge: en-GB
  content_charset: utf-8
)";

  auto result = parse_file_content(YAML, "warn_bf.yaml");
  REQUIRE(result.ok());
  CHECK(result.errata.severity() == ERRATA_DIAG);
  CHECK_FALSE(result.value.content_language.has_value());
  REQUIRE(result.value.content_charset.has_value());
  CHECK(result.value.content_charset.value() == "utf-8");
  REQUIRE_FALSE(result.errata.empty());

  std::string const text = collect_errata(result.errata);
  CHECK(text.find("Content-Language") != std::string::npos);
  CHECK(text.find("content_langauge") != std::string::npos);
  CHECK(text.find("warn_bf.yaml") != std::string::npos);
}

TEST_CASE("BodyFactoryParser rejects malformed inputs and reports filename", "[body_factory][parser][error]")
{
  SECTION("Missing body_factory key preserves unknown top-level typo diagnostic")
  {
    auto result = parse_file_content("body_factroy:\n  content_language: en\n", "missing_top.yaml");
    check_rejected(result);
    std::string const text = collect_errata(result.errata);
    CHECK(text.find("missing_top.yaml") != std::string::npos);
    CHECK(text.find("body_factroy") != std::string::npos);
  }

  SECTION("Explicit root null or tilde is rejected")
  {
    for (char const *doc : {"null\n", "~\n", "---\n"}) {
      auto result = parse_file_content(doc, "root_null.yaml");
      check_rejected(result);
      CHECK(collect_errata(result.errata).find("root_null.yaml") != std::string::npos);
    }
  }

  SECTION("Single document end marker is accepted, multiple documents are rejected")
  {
    auto ok_result = parse_file_content("body_factory:\n  content_type: text/plain; charset=utf-8\n...\n", "doc_end.yaml");
    REQUIRE(ok_result.ok());
    REQUIRE(ok_result.value.content_type.has_value());
    CHECK(ok_result.value.content_type.value() == "text/plain; charset=utf-8");

    auto second_valid =
      parse_file_content("body_factory:\n  content_language: en\n---\nbody_factory:\n  content_language: fr\n", "multi_doc.yaml");
    check_rejected(second_valid);
    CHECK(collect_errata(second_valid.errata).find("multi_doc.yaml") != std::string::npos);

    auto second_bad = parse_file_content("body_factory:\n  content_language: en\n---\n[unclosed", "multi_bad.yaml");
    check_rejected(second_bad);
    CHECK(collect_errata(second_bad.errata).find("multi_bad.yaml") != std::string::npos);
  }

  SECTION("Multiline scalars and control or NUL characters in header fields are rejected")
  {
    auto block_trailing_nl = parse_file_content("body_factory:\n  content_type: |\n    text/plain\n", "block_nl.yaml");
    check_rejected(block_trailing_nl);
    {
      std::string const text = collect_errata(block_trailing_nl.errata);
      CHECK(text.find("content_type") != std::string::npos);
      CHECK(text.find("block_nl.yaml") != std::string::npos);
    }

    auto multiline_inner =
      parse_file_content("body_factory:\n  content_type: |-\n    text/plain\n    charset=utf-8\n", "multi.yaml");
    check_rejected(multiline_inner);
    {
      std::string const text = collect_errata(multiline_inner.errata);
      CHECK(text.find("content_type") != std::string::npos);
      CHECK(text.find("multi.yaml") != std::string::npos);
    }

    auto embedded_ctl = parse_file_content("body_factory:\n  content_language: \"en\\r\"\n", "ctl_cr.yaml");
    check_rejected(embedded_ctl);
    {
      std::string const text = collect_errata(embedded_ctl.errata);
      CHECK(text.find("content_language") != std::string::npos);
      CHECK(text.find("ctl_cr.yaml") != std::string::npos);
    }

    auto embedded_bell = parse_file_content("body_factory:\n  content_charset: \"utf\\x07-8\"\n", "ctl_bel.yaml");
    check_rejected(embedded_bell);
    {
      std::string const text = collect_errata(embedded_bell.errata);
      CHECK(text.find("content_charset") != std::string::npos);
      CHECK(text.find("ctl_bel.yaml") != std::string::npos);
    }

    BodyFactoryParser parser;
    std::string const nul_yaml("body_factory:\n  content_language: \"en\0fr\"\n", 41);
    auto              embedded_nul = parser.parse_yaml(nul_yaml, "ctl_nul.yaml");
    check_rejected(embedded_nul);
    {
      std::string const text = collect_errata(embedded_nul.errata);
      CHECK(text.find("content_language") != std::string::npos);
      CHECK(text.find("ctl_nul.yaml") != std::string::npos);
    }

    auto quoted_nul = parse_file_content("body_factory:\n  content_type: \"text/plain\\0extra\"\n", "yaml_nul.yaml");
    check_rejected(quoted_nul);
    {
      std::string const text = collect_errata(quoted_nul.errata);
      CHECK(text.find("content_type") != std::string::npos);
      CHECK(text.find("yaml_nul.yaml") != std::string::npos);
    }

    auto spaces_only = parse_file_content("body_factory:\n  content_type: \"   \"\n", "spaces.yaml");
    check_rejected(spaces_only);
    CHECK(collect_errata(spaces_only.errata).find("spaces.yaml") != std::string::npos);

    for (char const *ws_val : {"\"\\ttext/plain\"", "\"text/plain\\t\"", "\" text/plain\""}) {
      auto edge_ws = parse_file_content(std::string("body_factory:\n  content_type: ") + ws_val + "\n", "edge_ws.yaml");
      check_rejected(edge_ws);
      CHECK(collect_errata(edge_ws.errata).find("edge_ws.yaml") != std::string::npos);
    }
  }

  SECTION("Duplicate recognized keys are rejected")
  {
    auto dup_top =
      parse_file_content("body_factory:\n  content_language: en\nbody_factory:\n  content_language: fr\n", "dup_top.yaml");
    check_rejected(dup_top);
    {
      std::string const text = collect_errata(dup_top.errata);
      CHECK(text.find("body_factory") != std::string::npos);
      CHECK(text.find("dup_top.yaml") != std::string::npos);
    }

    auto dup_field = parse_file_content("body_factory:\n  content_type:\n  content_type: text/plain\n", "dup_field.yaml");
    check_rejected(dup_field);
    {
      std::string const text = collect_errata(dup_field.errata);
      CHECK(text.find("content_type") != std::string::npos);
      CHECK(text.find("dup_field.yaml") != std::string::npos);
    }
  }

  SECTION("Non-map body_factory value")
  {
    auto result = parse_file_content("body_factory:\n  - en\n", "not_map.yaml");
    check_rejected(result);
    CHECK(collect_errata(result.errata).find("not_map.yaml") != std::string::npos);
  }

  SECTION("Non-scalar field value")
  {
    auto result = parse_file_content("body_factory:\n  content_language:\n    - en\n    - fr\n", "non_scalar.yaml");
    check_rejected(result);
    std::string const err_text = collect_errata(result.errata);
    CHECK(err_text.find("non_scalar.yaml") != std::string::npos);
    CHECK(err_text.find("content_language") != std::string::npos);
  }

  SECTION("YAML parse error")
  {
    auto result = parse_file_content("body_factory: [unclosed", "bad_syntax.yaml");
    check_rejected(result);
    CHECK(collect_errata(result.errata).find("bad_syntax.yaml") != std::string::npos);
  }

  SECTION("Missing file")
  {
    BodyFactoryParser parser;
    auto              result = parser.parse("/nonexistent/path/body_factory.yaml");
    check_rejected(result);
    CHECK(result.file_not_found);
  }
}

TEST_CASE("BodyFactory legacy parser and YAML marshaller", "[config][body_factory]")
{
  config::BodyFactoryParser     parser;
  config::BodyFactoryMarshaller marshaller;

  SECTION("Parse legacy .body_factory_info and round-trip through YAML")
  {
    auto legacy = parser.parse_legacy_content("# comment\n"
                                              "content-language: ko-KR\n"
                                              "CONTENT-CHARSET: iso-2022-kr\n"
                                              "Content-Type: text/html; charset=iso-2022-kr\n"
                                              "Unknown-Header: ignored\n"
                                              "malformed_line_without_colon\n");
    REQUIRE(legacy.ok());
    REQUIRE(legacy.value.content_language == "ko-KR");
    REQUIRE(legacy.value.content_charset == "iso-2022-kr");
    REQUIRE(legacy.value.content_type == "text/html; charset=iso-2022-kr");

    std::string const yaml       = marshaller.to_yaml(legacy.value);
    auto              round_trip = parser.parse_yaml(yaml);
    REQUIRE(round_trip.ok());
    CHECK(round_trip.value.content_language == "ko-KR");
    CHECK(round_trip.value.content_charset == "iso-2022-kr");
    CHECK(round_trip.value.content_type == "text/html; charset=iso-2022-kr");
  }

  SECTION("Empty or comment-only legacy file marshals to empty body_factory map")
  {
    auto legacy = parser.parse_legacy_content("# only comments\n\n");
    REQUIRE(legacy.ok());
    auto round_trip = parser.parse_yaml(marshaller.to_yaml(legacy.value));
    REQUIRE(round_trip.ok());
    CHECK_FALSE(round_trip.value.content_language.has_value());
    CHECK_FALSE(round_trip.value.content_charset.has_value());
    CHECK_FALSE(round_trip.value.content_type.has_value());
  }

  SECTION("Missing legacy file")
  {
    auto result = parser.parse_legacy("/nonexistent/path/.body_factory_info");
    check_rejected(result);
    CHECK(result.file_not_found);
  }
}
