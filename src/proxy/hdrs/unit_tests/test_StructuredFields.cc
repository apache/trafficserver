/** @file

   Catch-based tests for StructuredFields.cc

   @par License

   Licensed to the Apache Software Foundation (ASF) under one or more contributor license agreements.
   See the NOTICE file distributed with this work for additional information regarding copyright
   ownership.  The ASF licenses this file to you under the Apache License, Version 2.0 (the
   "License"); you may not use this file except in compliance with the License.  You may obtain a
   copy of the License at

      http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software distributed under the License
   is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
   or implied. See the License for the specific language governing permissions and limitations under
   the License.
 */

#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "proxy/hdrs/StructuredFields.h"

using structured_fields::parse_dictionary;
using structured_fields::Type;

namespace
{
struct DictionarySyntaxCase {
  const char *description;
  const char *value;
  bool        valid;
};
} // namespace

TEST_CASE("StructuredFields Dictionary Syntax", "[proxy][structured_fields]")
{
  // clang-format off
  static const std::vector<DictionarySyntaxCase> cases = {
    {"empty",                               "",                          true },
    {"only spaces",                         "   ",                       true },
    {"one member",                          "a=1",                       true },
    {"two members",                         "a=1, b=2",                  true },
    {"no space after comma",                "a=1,b=2",                   true },
    {"spaces before comma",                 "a=1  , b=2",                true },
    {"tab after comma",                     "a=1,\tb=2",                 true },
    {"leading and trailing spaces",         " a=1 ",                     true },
    {"key starts with star",                "*a=1",                      true },
    {"key with all allowed characters",     "a0_-.*=1",                  true },
    {"member with parameters",              "a=1;p=2;q",                 true },
    {"boolean member with parameters",      "a;p=2",                     true },
    {"space after semicolon",               "a=1; p=2",                  true },
    {"parameters on list items and list",   "a=(1;p 2;q=3);r",           true },
    {"inner list",                          "a=(1 \"b\" c);p=1",         true },
    {"empty inner list",                    "a=()",                      true },
    {"token with colon and slash",          "a=b:c/d",                   true },
    {"byte sequence",                       "a=:aGVsbG8=:",              true },
    {"byte sequence without padding",       "a=:aGVsbG8:",               true },
    {"empty byte sequence",                 "a=::",                      true },
    {"byte sequence with non-zero pad bits", "a=:iZ==:",                 true },
    {"byte sequence in a parameter",        "a=1;p=:aGVsbG8=:",          true },
    {"date",                                "a=@1659578233",             true },
    {"display string",                      "a=%\"f%c3%bc\"",            true },
    {"highest code point U+10FFFF",         "a=%\"%f4%8f%bf%bf\"",       true },
    {"string with escapes",                 "a=\"b\\\"c\\\\\"",          true },
    {"15 digit integer",                    "a=999999999999999",         true },
    {"12 digit decimal",                    "a=999999999999.999",        true },

    {"trailing comma",                      "a=1,",                      false},
    {"leading comma",                       ",a=1",                      false},
    {"missing comma",                       "a=1 b=2",                   false},
    {"uppercase key",                       "A=1",                       false},
    {"key starts with digit",               "1a=1",                      false},
    {"key starts with ampersand",           "a=1, &&&&&",                false},
    {"space before equals",                 "a =1",                      false},
    {"space after equals",                  "a= 1",                      false},
    {"no value after equals",               "a=",                        false},
    {"uppercase parameter key",             "a=1;P=2",                   false},
    {"tab after semicolon",                 "a=1;\tp=2",                 false},
    {"missing parameter key",               "a=1;",                      false},
    {"missing parameter value",             "a=1;p=",                    false},
    {"inner list as parameter value",       "a=1;p=(2)",                 false},
    {"bad parameter on implicit true",      "a;p=",                      false},
    {"bad parameter on inner list item",    "a=(1;p=)",                  false},
    {"bad parameter on inner list",         "a=(1);p=",                  false},
    {"unclosed inner list",                 "a=(1 2",                    false},
    {"comma in inner list",                 "a=(1,2)",                   false},
    {"16 digit integer",                    "a=1000000000000000",        false},
    {"13 digit decimal",                    "a=1000000000000.1",         false},
    {"decimal with 4 fraction digits",      "a=1.2345",                  false},
    {"decimal with no fraction digits",     "a=1.",                      false},
    {"minus sign only",                     "a=-",                       false},
    {"unclosed string",                     "a=\"b",                     false},
    {"bad escape in string",                "a=\"b\\c\"",                false},
    {"control character in string",        "a=\"b\tc\"",                false},
    {"bad boolean",                         "a=?2",                      false},
    {"bad byte sequence character",         "a=:aGVs!:",                 false},
    {"unclosed byte sequence",              "a=:aGVs",                   false},
    {"byte sequence with one character",    "a=:a:",                     false},
    {"padding at start of byte sequence",   "a=:=aGVsbG8=:",             false},
    {"padding in middle of byte sequence",  "a=:a=GVsbG8=:",             false},
    {"too much padding",                    "a=:aGVsbG8==:",             false},
    {"three padding characters",            "a=:aG===:",                 false},
    {"bad byte sequence in a parameter",    "a=1;p=:a:",                 false},
    {"base64url byte sequence",             "a=:_-Ah:",                  false},
    {"decimal date",                        "a=@1.5",                    false},
    {"uppercase hex in display string",     "a=%\"%C3%BC\"",             false},
    {"truncated UTF-8 sequence",            "a=%\"%c3\"",                false},
    {"invalid continuation byte",           "a=%\"%c3%41\"",             false},
    {"overlong UTF-8 sequence",             "a=%\"%c0%af\"",             false},
    {"UTF-8 surrogate U+D800",              "a=%\"%ed%a0%80\"",          false},
    {"above U+10FFFF",                      "a=%\"%f4%90%80%80\"",       false},
    {"display string without quote",        "a=%f",                      false},
    {"bad bare item",                       "a=!",                       false},
  };
  // clang-format on

  auto test_case = GENERATE(from_range(cases));
  CAPTURE(test_case.description, test_case.value);

  CHECK(parse_dictionary(test_case.value).has_value() == test_case.valid);
}

TEST_CASE("StructuredFields Dictionary Values", "[proxy][structured_fields]")
{
  SECTION("types and values")
  {
    auto members = parse_dictionary("a=-5, b, c=?0, d=\"x\\\"y\", e=tok, f=1.5, g=(1 2), h=@10, i=:YQ==:");
    REQUIRE(members.has_value());
    REQUIRE(members->size() == 9);

    CHECK((*members)[0].key == "a");
    CHECK((*members)[0].type == Type::Integer);
    CHECK((*members)[0].integer == -5);

    CHECK((*members)[1].type == Type::Boolean);
    CHECK((*members)[1].boolean == true);

    CHECK((*members)[2].type == Type::Boolean);
    CHECK((*members)[2].boolean == false);

    CHECK((*members)[3].type == Type::String);
    CHECK((*members)[3].string == "x\"y");

    CHECK((*members)[4].type == Type::Token);
    CHECK((*members)[5].type == Type::Decimal);
    CHECK((*members)[6].type == Type::InnerList);

    CHECK((*members)[7].type == Type::Date);
    CHECK((*members)[7].integer == 10);

    CHECK((*members)[8].type == Type::ByteSequence);
  }

  SECTION("a repeated key keeps its first position and its last value")
  {
    auto members = parse_dictionary("a=1, b=2, a=3");
    REQUIRE(members.has_value());
    REQUIRE(members->size() == 2);
    CHECK((*members)[0].key == "a");
    CHECK((*members)[0].integer == 3);
    CHECK((*members)[1].key == "b");
  }

  SECTION("parameters do not change the value")
  {
    auto members = parse_dictionary("max-age=60;foo=bar");
    REQUIRE(members.has_value());
    REQUIRE(members->size() == 1);
    CHECK((*members)[0].type == Type::Integer);
    CHECK((*members)[0].integer == 60);
  }
}
