/**
  @file Test for Regex.cc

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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "tscore/ink_assert.h"
#include "tscore/ink_defs.h"
#include "tsutil/Regex.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

struct subject_match_t {
  std::string_view subject;
  bool             match;
};

struct test_t {
  std::string_view             regex;
  std::vector<subject_match_t> tests;
};

std::vector<test_t> test_data{
  {
   {{R"(^foo)"}, {{{{"foo"}, true}, {{"bar"}, false}, {{"foobar"}, true}, {{"foobarbaz"}, true}}}},
   {{R"(foo$)"}, {{{{"foo"}, true}, {{"bar"}, false}, {{"foobar"}, false}, {{"foobarbaz"}, false}}}},
   // url regular expression
    {{R"(^(https?:\/\/)?([\da-z\.-]+)\.([a-z\.]{2,6})([\/\w \.-]*)*\/?$)"},
     {{{{"http://www.example.com"}, true},
       {{"https://www.example.com"}, true},
       {{"http://~example.com"}, false},
       {{"http://www.example.com/foo/bar"}, true}}}},
   // ip address regular expression
    {R"(^(?:(?:25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)\.){3}(?:25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)$)",
     {{{{"1.2.3.4"}, true}, {{"127.0.0.1"}, true}, {{"256.256.256.256"}, false}, {{".1.1.1.1"}, false}}}},
   }
};

// test case insensitive test data
std::vector<test_t> test_data_case_insensitive{
  {
   {{R"(^foo)"}, {{{{"FoO"}, true}, {{"bar"}, false}, {{"foObar"}, true}, {{"foobaRbaz"}, true}}}},
   {{R"(foo$)"}, {{{{"foO"}, true}, {{"bar"}, false}, {{"foobar"}, false}, {{"foobarbaz"}, false}}}},
   }
};

// test case for anchored flag
std::vector<test_t> test_data_anchored{
  {
   {{R"(foo)"}, {{{{"foo"}, true}, {{"bar"}, false}, {{"foobar"}, true}, {{"foobarbaz"}, true}}}},
   {{R"(bar)"}, {{{{"foo"}, false}, {{"bar"}, true}, {{"foobar"}, false}, {{"foobarbaz"}, false}}}},
   }
};

struct submatch_t {
  std::string_view              subject;
  int32_t                       count;
  std::vector<std::string_view> submatches;
};

struct submatch_test_t {
  std::string_view        regex;
  int32_t                 capture_count;
  std::vector<submatch_t> tests;
};

std::vector<submatch_test_t> submatch_test_data{
  {
   {{R"(^foo)"}, 0, {{{{"foo"}, 1, {{"foo"}}}, {{"bar"}, -1, {}}, {{"foobar"}, 1, {{"foo"}}}, {{"foobarbaz"}, 1, {{"foo"}}}}}},
   {{R"(foo$)"}, 0, {{{{"foo"}, 1, {{"foo"}}}, {{"bar"}, -1, {}}, {{"foobar"}, -1, {}}, {{"foobarbaz"}, -1, {}}}}},
   {{R"(^(foo)(bar))"}, 2, {{{{"foobar"}, 3, {{"foobar", "foo", "bar"}}}, {{"barfoo"}, -1, {}}, {{"foo"}, -1, {}}}}},
   }
};

TEST_CASE("Regex", "[libts][Regex]")
{
  // case sensitive test
  for (auto &item : test_data) {
    CAPTURE(item.regex);
    Regex r;
    REQUIRE(r.compile(item.regex.data()) == true);

    for (auto &test : item.tests) {
      CAPTURE(test.subject, test.match);
      REQUIRE(r.exec(test.subject.data()) == test.match);
    }
  }

  // case insensitive test
  for (auto &item : test_data_case_insensitive) {
    CAPTURE(item.regex);
    Regex r;
    REQUIRE(r.compile(item.regex.data(), RE_CASE_INSENSITIVE) == true);

    for (auto &test : item.tests) {
      CAPTURE(test.subject, test.match);
      REQUIRE(r.exec(test.subject.data()) == test.match);
    }
  }

  // case anchored test
  for (auto &item : test_data_anchored) {
    CAPTURE(item.regex);
    Regex r;
    REQUIRE(r.compile(item.regex.data(), RE_ANCHORED) == true);

    for (auto &test : item.tests) {
      CAPTURE(test.subject, test.match);
      REQUIRE(r.exec(test.subject.data()) == test.match);
    }
  }

  // test getting submatches with operator[]
  for (auto &item : submatch_test_data) {
    CAPTURE(item.regex, item.capture_count);
    Regex r;
    REQUIRE(r.compile(item.regex.data()) == true);
    REQUIRE(r.get_capture_count() == item.capture_count);

    for (auto &test : item.tests) {
      CAPTURE(test.subject, test.count);
      RegexMatches matches;
      REQUIRE(r.exec(test.subject.data(), matches) == test.count);
      REQUIRE(matches.size() == test.count);

      for (int32_t i = 0; i < test.count; i++) {
        REQUIRE(matches[i] == test.submatches[i]);
      }
    }
  }

  // test getting submatches with ovector pointer
  for (auto &item : submatch_test_data) {
    CAPTURE(item.regex, item.capture_count);
    Regex r;
    REQUIRE(r.compile(item.regex.data()) == true);
    REQUIRE(r.get_capture_count() == item.capture_count);

    for (auto &test : item.tests) {
      CAPTURE(test.subject, test.count);
      RegexMatches matches;
      REQUIRE(r.exec(test.subject.data(), matches) == test.count);
      REQUIRE(matches.size() == test.count);

      size_t *ovector = matches.get_ovector_pointer();
      for (int32_t i = 0; i < test.count; i++) {
        REQUIRE(test.submatches[i] == std::string_view{test.subject.data() + ovector[i * 2], ovector[i * 2 + 1] - ovector[i * 2]});
      }
    }
  }

  // test for invalid regular expression
  {
    Regex r;
    REQUIRE(r.compile(R"((\d+)", RE_CASE_INSENSITIVE) == false);
  }

  // test for not compiling regular expression
  {
    Regex        r;
    RegexMatches matches;
    REQUIRE(r.exec("foo") == false);
    REQUIRE(r.exec("foo", matches) == RE_ERROR_NULL);
  }

  // test for recompiling the regular expression
  {
    Regex r;
    REQUIRE(r.compile(R"(foo)") == true);
    REQUIRE(r.exec("foo") == true);
    REQUIRE(r.compile(R"(bar)") == true);
    REQUIRE(r.exec("bar") == true);
  }

// test with matches set to 100, don't run the test in debug mode or the test will abort with a message to increase the buffer size
#ifndef DEBUG
  {
    Regex        r;
    RegexMatches matches(100);
    REQUIRE(r.compile(R"(foo)") == true);
    REQUIRE(r.exec("foo", matches) == 1);
  }
#endif
}

TEST_CASE("Regex RE_NOTEMPTY flag behavior", "[libts][Regex][flags][RE_NOTEMPTY]")
{
  // Pattern that only matches empty string
  Regex r;
  REQUIRE(r.compile("^$") == true);

  SECTION("default exec matches empty subject")
  {
    // boolean overload
    CHECK(r.exec(std::string_view("")) == true);

    // matches overload should return 1 (one match - the whole subject)
    RegexMatches matches;
    CHECK(r.exec(std::string_view(""), matches) == 1);
    CHECK(matches.size() == 1);
    CHECK(matches[0] == std::string_view(""));
  }

  SECTION("RE_NOTEMPTY prevents empty matches")
  {
    // boolean overload with RE_NOTEMPTY should not match
    CHECK(r.exec(std::string_view(""), RE_NOTEMPTY) == false);

    // matches overload should return RE_ERROR_NOMATCH
    RegexMatches matches;
    int          rc = r.exec(std::string_view(""), matches, RE_NOTEMPTY);
    CHECK(rc == RE_ERROR_NOMATCH);
  }

  SECTION("non-empty subject unaffected by RE_NOTEMPTY for this pattern")
  {
    // '^$' should not match 'a' in any case
    CHECK(r.exec(std::string_view("a")) == false);
    CHECK(r.exec(std::string_view("a"), RE_NOTEMPTY) == false);
  }
}

TEST_CASE("Regex error codes", "[libts][Regex][errors]")
{
  SECTION("RE_ERROR_NULL when regex not compiled")
  {
    Regex        r;
    RegexMatches matches;

    // exec on uncompiled regex should return RE_ERROR_NULL
    CHECK(r.exec("test", matches) == RE_ERROR_NULL);
  }

  SECTION("RE_ERROR_NOMATCH when pattern does not match")
  {
    Regex r;
    REQUIRE(r.compile(R"(^foo$)") == true);

    RegexMatches matches;

    // Pattern does not match, should return RE_ERROR_NOMATCH
    CHECK(r.exec("bar", matches) == RE_ERROR_NOMATCH);
    CHECK(r.exec("foobar", matches) == RE_ERROR_NOMATCH);
    CHECK(r.exec("", matches) == RE_ERROR_NOMATCH);

    // The following should match and return 1 (which shouldn't be RE_ERROR_NOMATCH)
    CHECK(r.exec("foo", matches) != RE_ERROR_NOMATCH);
    CHECK(r.exec("foo", matches) == 1);
  }

  SECTION("Compile error returns detailed error message")
  {
    Regex       r;
    std::string error;
    int         erroffset;

    // Unclosed parenthesis should fail with error message
    CHECK(r.compile(R"((unclosed)", error, erroffset) == false);
    CHECK(!error.empty());
    CHECK(erroffset > 0);

    // Invalid escape sequence
    error.clear();
    erroffset = 0;
    CHECK(r.compile(R"(\k)", error, erroffset) == false);
    CHECK(!error.empty());

    // Invalid character class
    error.clear();
    erroffset = 0;
    CHECK(r.compile(R"([z-a])", error, erroffset) == false);
    CHECK(!error.empty());
  }
}

TEST_CASE("Regex::empty()", "[libts][Regex][empty]")
{
  SECTION("newly constructed Regex is empty")
  {
    Regex r;
    CHECK(r.empty() == true);
  }

  SECTION("compiled Regex is not empty")
  {
    Regex r;
    REQUIRE(r.compile("test") == true);
    CHECK(r.empty() == false);
  }

  SECTION("failed compilation leaves Regex empty")
  {
    Regex r;
    REQUIRE(r.compile("(invalid") == false);
    CHECK(r.empty() == true);
  }

  SECTION("recompiling non-empty Regex")
  {
    Regex r;
    REQUIRE(r.compile("foo") == true);
    CHECK(r.empty() == false);

    REQUIRE(r.compile("bar") == true);
    CHECK(r.empty() == false);
  }
}

TEST_CASE("Regex move semantics", "[libts][Regex][move]")
{
  SECTION("move constructor")
  {
    Regex r1;
    REQUIRE(r1.compile("^test$") == true);
    CHECK(r1.exec("test") == true);
    CHECK(r1.empty() == false);

    // Move construct r2 from r1
    Regex r2(std::move(r1));
    CHECK(r2.empty() == false);
    CHECK(r2.exec("test") == true);
    CHECK(r2.exec("foo") == false);
  }

  SECTION("move assignment operator")
  {
    Regex r1;
    REQUIRE(r1.compile("^test$") == true);

    Regex r2;
    REQUIRE(r2.compile("^foo$") == true);

    // Move assign r1 to r2
    r2 = std::move(r1);
    CHECK(r2.empty() == false);
    CHECK(r2.exec("test") == true);
    CHECK(r2.exec("foo") == false);
  }

  SECTION("move empty Regex")
  {
    Regex r1; // empty
    Regex r2(std::move(r1));
    CHECK(r2.empty() == true);
  }
}

TEST_CASE("Regex RE_UNANCHORED flag", "[libts][Regex][flags][RE_UNANCHORED]")
{
  SECTION("RE_UNANCHORED allows matching anywhere in multiline text")
  {
    Regex r;
    // Pattern that should match "test" at start of any line
    REQUIRE(r.compile("^test", RE_UNANCHORED) == true);

    // Should match at start of string
    CHECK(r.exec("test\nfoo") == true);

    // Should match after newline (multiline mode)
    CHECK(r.exec("foo\ntest") == true);

    // Should not match in middle of line
    CHECK(r.exec("foo test") == false);
  }

  SECTION("default (without RE_UNANCHORED) only matches at string start")
  {
    Regex r;
    REQUIRE(r.compile("^test") == true);

    // Should match at start
    CHECK(r.exec("test\nfoo") == true);

    // Should NOT match after newline without RE_UNANCHORED
    CHECK(r.exec("foo\ntest") == false);
  }
}

TEST_CASE("RegexMatches edge cases", "[libts][Regex][RegexMatches]")
{
  SECTION("RegexMatches size after no match")
  {
    Regex        r;
    RegexMatches matches;
    REQUIRE(r.compile("test") == true);

    int count = r.exec("nomatch", matches);
    CHECK(count == RE_ERROR_NOMATCH);
    CHECK(matches.size() == RE_ERROR_NOMATCH);
  }

  SECTION("RegexMatches operator[] with various capture counts")
  {
    Regex r;
    REQUIRE(r.compile("(\\w+)-(\\d+)-(\\w+)") == true);

    RegexMatches matches;
    int          count = r.exec("foo-123-bar", matches);
    CHECK(count == 4); // whole match + 3 groups

    CHECK(matches[0] == "foo-123-bar");
    CHECK(matches[1] == "foo");
    CHECK(matches[2] == "123");
    CHECK(matches[3] == "bar");
  }

  SECTION("RegexMatches with zero-length captures")
  {
    Regex r;
    REQUIRE(r.compile("(\\w*)-(\\w*)") == true);

    RegexMatches matches;

    // First group empty, second has content
    int count = r.exec("-foo", matches);
    CHECK(count == 3);
    CHECK(matches[0] == "-foo");
    CHECK(matches[1] == "");
    CHECK(matches[2] == "foo");
  }

  SECTION("RegexMatches with optional groups")
  {
    Regex r;
    REQUIRE(r.compile("(\\w+)-(\\d+)?") == true);

    RegexMatches matches;

    // With optional group present
    int count = r.exec("foo-123", matches);
    CHECK(count == 3);
    CHECK(matches[1] == "foo");
    CHECK(matches[2] == "123");

    // With optional group absent - note: PCRE2 may still count it
    count = r.exec("foo-", matches);
    CHECK(count >= 2); // At least whole match + first group
    CHECK(matches[1] == "foo");
  }

  SECTION("RegexMatches with a non-participating group before a participating one")
  {
    // pcre2_match() returns one past the highest participating group, so an earlier optional group
    // that did not participate is still within that count. Its offsets are unset.
    Regex r;
    REQUIRE(r.compile("(a)?(b)"));

    RegexMatches matches;
    int          count = r.exec("b", matches);

    CHECK(count == 3);
    CHECK(matches[0] == "b");
    CHECK(matches[1] == "");
    CHECK(matches[2] == "b");
    CHECK(matches[1].data() != nullptr);
  }

  SECTION("RegexMatches past what the match populated")
  {
    // The ovector holds a fixed number of pairs regardless of the pattern, and pcre2_match() writes
    // no further than the highest participating group. Reading past that must not build a view over
    // the uninitialized remainder of the buffer.
    Regex r;
    REQUIRE(r.compile("(.*-)(\\d+)(\\?.*)?$"));

    RegexMatches matches;
    int          count = r.exec("/img-7", matches);

    // Three groups defined, but the trailing optional one did not participate.
    CHECK(r.get_capture_count() == 3);
    CHECK(count == 3);
    CHECK(matches[1] == "/img-");
    CHECK(matches[2] == "7");

    // A group the pattern defines that the match did not reach, ...
    CHECK(matches[3] == "");
    CHECK(matches[3].data() != nullptr);

    // ... and an index past the pattern's groups entirely, still inside the allocated ovector.
    CHECK(matches[9] == "");
    CHECK(matches[9].data() != nullptr);
  }

  SECTION("RegexMatches after a failed match")
  {
    Regex r;
    REQUIRE(r.compile("(a)(b)"));

    RegexMatches matches;
    CHECK(r.exec("zz", matches) < 0);

    CHECK(matches[0] == "");
    CHECK(matches[0].data() != nullptr);
  }
}

TEST_CASE("Regex with special characters", "[libts][Regex][special]")
{
  SECTION("escaped special characters")
  {
    Regex r;
    REQUIRE(r.compile(R"(\$\d+\.\d+)") == true);

    CHECK(r.exec("$123.45") == true);
    CHECK(r.exec("123.45") == false);
    CHECK(r.exec("$12.3") == true);
  }

  SECTION("character classes")
  {
    Regex r;
    REQUIRE(r.compile(R"([A-Z][a-z]+)") == true);

    CHECK(r.exec("Hello") == true);
    CHECK(r.exec("hello") == false);
    CHECK(r.exec("HELLO") == false);
  }

  SECTION("quantifiers")
  {
    Regex r;
    REQUIRE(r.compile(R"(\d{3}-\d{4})") == true);

    CHECK(r.exec("123-4567") == true);
    CHECK(r.exec("12-4567") == false);
    CHECK(r.exec("123-456") == false);
  }

  SECTION("alternation")
  {
    Regex r;
    REQUIRE(r.compile(R"(foo|bar|baz)") == true);

    CHECK(r.exec("foo") == true);
    CHECK(r.exec("bar") == true);
    CHECK(r.exec("baz") == true);
    CHECK(r.exec("qux") == false);
  }
}

TEST_CASE("Regex with complex patterns", "[libts][Regex][complex]")
{
  SECTION("greedy vs non-greedy quantifiers")
  {
    Regex greedy, non_greedy;
    REQUIRE(greedy.compile(R"(<.*>)") == true);
    REQUIRE(non_greedy.compile(R"(<.*?>)") == true);

    RegexMatches matches;

    // Greedy matches everything
    int count = greedy.exec("<div>content</div>", matches);
    CHECK(count == 1);
    CHECK(matches[0] == "<div>content</div>");

    // Non-greedy matches just first tag
    count = non_greedy.exec("<div>content</div>", matches);
    CHECK(count == 1);
    CHECK(matches[0] == "<div>");
  }

  SECTION("lookahead assertions")
  {
    Regex r;
    // Match "foo" only if followed by "bar"
    REQUIRE(r.compile(R"(foo(?=bar))") == true);

    CHECK(r.exec("foobar") == true);
    CHECK(r.exec("foobaz") == false);
    CHECK(r.exec("foo") == false);
  }

  SECTION("negative lookahead")
  {
    Regex r;
    // Match "foo" only if NOT followed by "bar"
    REQUIRE(r.compile(R"(foo(?!bar))") == true);

    CHECK(r.exec("foobar") == false);
    CHECK(r.exec("foobaz") == true);
    CHECK(r.exec("foo") == true);
  }

  SECTION("word boundaries")
  {
    Regex r;
    REQUIRE(r.compile(R"(\btest\b)") == true);

    CHECK(r.exec("test") == true);
    CHECK(r.exec("a test here") == true);
    CHECK(r.exec("testing") == false);
    CHECK(r.exec("attest") == false);
  }
}

TEST_CASE("Regex recompilation behavior", "[libts][Regex][recompile]")
{
  SECTION("recompile frees previous pattern")
  {
    Regex r;

    REQUIRE(r.compile("foo") == true);
    CHECK(r.exec("foo") == true);
    CHECK(r.exec("bar") == false);

    // Recompile with different pattern
    REQUIRE(r.compile("bar") == true);
    CHECK(r.exec("bar") == true);
    CHECK(r.exec("foo") == false);
  }

  SECTION("recompile after failed compilation")
  {
    Regex r;

    // First compilation fails
    REQUIRE(r.compile("(invalid") == false);
    CHECK(r.empty() == true);

    // Should still be able to compile successfully
    REQUIRE(r.compile("valid") == true);
    CHECK(r.empty() == false);
    CHECK(r.exec("valid") == true);
  }

  SECTION("a failed recompile leaves the working pattern in place")
  {
    // compile() is a transaction. A pattern that fails to compile must not disturb the
    // pattern already held, because the alternative is worse than either outcome: freeing
    // the old pattern before knowing the new one compiles leaves a dangling pointer that
    // empty() reports as compiled and exec() hands to pcre2_match.
    Regex r;
    REQUIRE(r.compile("foo") == true);

    REQUIRE(r.compile("(invalid") == false);

    CHECK(r.empty() == false);
    CHECK(r.exec("foo") == true);
    CHECK(r.exec("bar") == false);

    // And the object is still usable for a later successful compile.
    REQUIRE(r.compile("bar") == true);
    CHECK(r.exec("bar") == true);
  }

  SECTION("a failed recompile leaves captures working")
  {
    Regex r;
    REQUIRE(r.compile("^(a+)(b+)$") == true);

    REQUIRE(r.compile("(unterminated") == false);

    RegexMatches matches;
    REQUIRE(r.exec("aaabb", matches) == 3);
    CHECK(matches[1] == "aaa");
    CHECK(matches[2] == "bb");
  }

  SECTION("recompile with different flags")
  {
    Regex r;

    REQUIRE(r.compile("test") == true);
    CHECK(r.exec("TEST") == false);

    // Recompile with case insensitive flag
    REQUIRE(r.compile("test", RE_CASE_INSENSITIVE) == true);
    CHECK(r.exec("TEST") == true);
  }
}

TEST_CASE("Regex copy constructor", "[libts][Regex][copy]")
{
  SECTION("Copy constructor creates independent copy")
  {
    Regex original;
    REQUIRE(original.compile(R"(^test\d+$)") == true);

    // Test original works
    CHECK(original.exec("test123") == true);
    CHECK(original.exec("test") == false);

    // Copy using copy constructor
    Regex copy(original);

    // Both should work independently
    CHECK(copy.exec("test123") == true);
    CHECK(copy.exec("test") == false);
    CHECK(original.exec("test456") == true);
    CHECK(original.exec("test") == false);
  }

  SECTION("Copy constructor with capture groups")
  {
    Regex original;
    REQUIRE(original.compile(R"(^(\w+)@(\w+)\.(\w+)$)") == true);

    Regex copy(original);

    // Test both original and copy with captures
    RegexMatches original_matches;
    REQUIRE(original.exec("user@example.com", original_matches) == 4);
    CHECK(original_matches[0] == "user@example.com");
    CHECK(original_matches[1] == "user");
    CHECK(original_matches[2] == "example");
    CHECK(original_matches[3] == "com");

    RegexMatches copy_matches;
    REQUIRE(copy.exec("admin@test.org", copy_matches) == 4);
    CHECK(copy_matches[0] == "admin@test.org");
    CHECK(copy_matches[1] == "admin");
    CHECK(copy_matches[2] == "test");
    CHECK(copy_matches[3] == "org");
  }

  SECTION("Copy constructor with empty regex")
  {
    Regex original; // Not compiled
    Regex copy(original);

    // Both should be empty
    CHECK(original.empty() == true);
    CHECK(copy.empty() == true);

    // Neither should match anything
    CHECK(original.exec("test") == false);
    CHECK(copy.exec("test") == false);
  }

  SECTION("Copy constructor with case insensitive flag")
  {
    Regex original;
    REQUIRE(original.compile(R"(^FOO$)", RE_CASE_INSENSITIVE) == true);

    Regex copy(original);

    // Both should match case-insensitively
    CHECK(original.exec("foo") == true);
    CHECK(original.exec("FOO") == true);
    CHECK(original.exec("FoO") == true);
    CHECK(copy.exec("foo") == true);
    CHECK(copy.exec("FOO") == true);
    CHECK(copy.exec("FoO") == true);
  }

  SECTION("Multiple copies can coexist")
  {
    Regex original;
    REQUIRE(original.compile(R"(\d+)") == true);

    Regex copy1(original);
    Regex copy2(original);
    Regex copy3(copy1);

    // All should work independently
    CHECK(original.exec("123") == true);
    CHECK(copy1.exec("456") == true);
    CHECK(copy2.exec("789") == true);
    CHECK(copy3.exec("000") == true);
  }

  SECTION("Copy can be stored in vector")
  {
    Regex pattern;
    REQUIRE(pattern.compile(R"(test\d+)") == true);

    std::vector<Regex> patterns;
    patterns.push_back(pattern);
    patterns.push_back(pattern);
    patterns.push_back(pattern);

    // All copies in vector should work
    for (auto &p : patterns) {
      CHECK(p.exec("test123") == true);
      CHECK(p.exec("test") == false);
    }
  }
}

TEST_CASE("Regex copy assignment", "[libts][Regex][copy]")
{
  SECTION("Copy assignment replaces existing pattern")
  {
    Regex regex1;
    Regex regex2;

    REQUIRE(regex1.compile(R"(foo)") == true);
    REQUIRE(regex2.compile(R"(bar)") == true);

    CHECK(regex1.exec("foo") == true);
    CHECK(regex1.exec("bar") == false);
    CHECK(regex2.exec("foo") == false);
    CHECK(regex2.exec("bar") == true);

    // Copy assign regex1 to regex2
    regex2 = regex1;

    // Now both should match "foo"
    CHECK(regex1.exec("foo") == true);
    CHECK(regex1.exec("bar") == false);
    CHECK(regex2.exec("foo") == true);
    CHECK(regex2.exec("bar") == false);
  }

  SECTION("Copy assignment from empty regex")
  {
    Regex compiled;
    Regex empty;

    REQUIRE(compiled.compile(R"(test)") == true);
    CHECK(compiled.exec("test") == true);

    // Assign empty to compiled
    compiled = empty;

    // Now compiled should be empty
    CHECK(compiled.empty() == true);
    CHECK(compiled.exec("test") == false);
  }

  SECTION("Copy assignment to empty regex")
  {
    Regex empty;
    Regex compiled;

    REQUIRE(compiled.compile(R"(test)") == true);

    // Assign compiled to empty
    empty = compiled;

    // Now empty should work
    CHECK(empty.exec("test") == true);
    CHECK(compiled.exec("test") == true);
  }

  SECTION("Self-assignment is safe")
  {
    Regex regex;
    REQUIRE(regex.compile(R"(test)") == true);

    // Self-assign (disable warning for intentional self-assignment test)
    // Use a pointer indirection to avoid compiler warnings about self-assignment
    Regex *ptr = &regex;
    regex      = *ptr;

    // Should still work
    CHECK(regex.exec("test") == true);
    CHECK(regex.exec("foo") == false);
  }

  SECTION("Copy assignment with capture groups")
  {
    Regex regex1;
    Regex regex2;

    REQUIRE(regex1.compile(R"(^(\d{3})-(\d{3})-(\d{4})$)") == true);
    REQUIRE(regex2.compile(R"(foo)") == true);

    regex2 = regex1;

    RegexMatches matches;
    REQUIRE(regex2.exec("123-456-7890", matches) == 4);
    CHECK(matches[0] == "123-456-7890");
    CHECK(matches[1] == "123");
    CHECK(matches[2] == "456");
    CHECK(matches[3] == "7890");
  }

  SECTION("Copy assignment chain")
  {
    Regex r1, r2, r3;
    REQUIRE(r1.compile(R"(test\d+)") == true);

    // Chain assignment
    r3 = r2 = r1;

    // All should work
    CHECK(r1.exec("test123") == true);
    CHECK(r2.exec("test456") == true);
    CHECK(r3.exec("test789") == true);
  }
}

TEST_CASE("Regex copy with RE_NOTEMPTY flag", "[libts][Regex][copy][flags]")
{
  SECTION("Copied regex preserves RE_NOTEMPTY behavior")
  {
    Regex original;
    REQUIRE(original.compile("^$") == true);

    Regex copy(original);

    // Both should have same behavior with RE_NOTEMPTY
    CHECK(original.exec(std::string_view("")) == true);
    CHECK(original.exec(std::string_view(""), RE_NOTEMPTY) == false);

    CHECK(copy.exec(std::string_view("")) == true);
    CHECK(copy.exec(std::string_view(""), RE_NOTEMPTY) == false);
  }
}

struct backref_test_t {
  std::string_view regex;
  bool             valid;
  int32_t          backref_max;
};

std::vector<backref_test_t> backref_test_data{
  {{""},                  true,  0 },
  {{R"(\b(\w+)\s+\1\b)"}, true,  1 },
  {{R"((.)\1)"},          true,  1 },
  {{R"((.)(.).\2\1)"},    true,  2 },
  {{R"((.\2\1)"},         false, -1},
};

TEST_CASE("Regex back reference counting", "[libts][Regex][get_backref_max]")
{
  auto item = GENERATE(from_range(backref_test_data));
  CAPTURE(item.regex, item.valid, item.backref_max);
  Regex r;
  REQUIRE(r.compile(item.regex) == item.valid);
  REQUIRE(r.get_backref_max() == item.backref_max);
}

struct options_test_t {
  std::string_view regex;
  std::string_view str;
  bool             valid;
  int32_t          rcode;
};

std::vector<options_test_t> options_test_data{
  {{"abc"},                          {"abc"},          true,  1                  },
  {{"abc"},                          {"a"},            true,  RE_ERROR_NOMATCH   },
  {{R"(^(\d{3})-(\d{3})-(\d{4})$)"}, {"123-456-7890"}, true,  RE_ERROR_MATCHLIMIT},
  {{"(."},                           {"a"},            false, RE_ERROR_NULL      },
};

TEST_CASE("Regex::Options match limit", "[libts][Regex][Options]")
{
  Regex::Options opts;
  opts.match_limit = 2;
  RegexMatches matches;

  auto item = GENERATE(from_range(options_test_data));
  CAPTURE(item.regex, item.str, item.valid, item.rcode);
  Regex r;
  REQUIRE(r.compile(item.regex) == item.valid);
  REQUIRE(r.exec(item.str, matches, 0, opts) == item.rcode);
}

TEST_CASE("Regex::Options does not leak between calls", "[libts][Regex][Options]")
{
  Regex r;
  REQUIRE(r.compile(R"(^(\d{3})-(\d{3})-(\d{4})$)"));

  RegexMatches   matches;
  Regex::Options limited;
  limited.match_limit = 2;

  REQUIRE(r.exec("123-456-7890", matches, 0, limited) == -47);
  REQUIRE(r.exec("123-456-7890", matches, 0) == 4);
  REQUIRE(r.exec("123-456-7890", matches, 0, Regex::Options{}) == 4);

  Regex::Options generous;
  generous.match_limit = 1000;
  REQUIRE(r.exec("123-456-7890", matches, 0, generous) == 4);
}

TEST_CASE("Regex::Options keeps the shared JIT stack", "[libts][Regex][Options]")
{
  Regex r;
  REQUIRE(r.compile(R"(^(?:(a)|b)*$)"));

  std::string const subject(8000, 'a');
  RegexMatches      matches;
  Regex::Options    opts;
  opts.match_limit = 100000000;

  int const shared_rc = r.exec(subject, matches, 0);
  int const opts_rc   = r.exec(subject, matches, 0, opts);
  CAPTURE(shared_rc, opts_rc);
  REQUIRE(opts_rc > 0);
  REQUIRE(shared_rc == opts_rc);
}

TEST_CASE("Regex RE_FULL_MATCH rejects trailing content", "[libts][Regex][full_match]")
{
  Regex re;
  REQUIRE(re.compile(R"(example\.com)", REFlags::RE_ANCHORED));

  RegexMatches matches;

  SECTION("exact input matches with RE_FULL_MATCH")
  {
    REQUIRE(re.exec("example.com", matches, REFlags::RE_FULL_MATCH) > 0);
  }

  SECTION("trailing content rejected with RE_FULL_MATCH")
  {
    int rc = re.exec("example.com.evil", matches, REFlags::RE_FULL_MATCH);
    REQUIRE(rc == RE_ERROR_NOMATCH);
  }

  SECTION("trailing content still matches without RE_FULL_MATCH")
  {
    REQUIRE(re.exec("example.com.evil", matches) > 0);
  }

  SECTION("bool exec overload honors RE_FULL_MATCH")
  {
    REQUIRE(re.exec("example.com", REFlags::RE_FULL_MATCH));
    REQUIRE_FALSE(re.exec("example.com.evil", REFlags::RE_FULL_MATCH));
  }
}

TEST_CASE("Regex RE_FULL_MATCH preserves capture groups and combines with other flags", "[libts][Regex][full_match]")
{
  RegexMatches matches;

  SECTION("captures available on full match")
  {
    Regex re;
    REQUIRE(re.compile(R"(^([a-z]+)\.([a-z]+)$)"));
    REQUIRE(re.exec("foo.bar", matches, REFlags::RE_FULL_MATCH) == 3);
    REQUIRE(matches[1] == "foo");
    REQUIRE(matches[2] == "bar");
  }

  SECTION("RE_FULL_MATCH composes with RE_CASE_INSENSITIVE")
  {
    Regex re;
    REQUIRE(re.compile(R"(example\.com)", REFlags::RE_CASE_INSENSITIVE | REFlags::RE_ANCHORED));
    REQUIRE(re.exec("EXAMPLE.COM", matches, REFlags::RE_FULL_MATCH) > 0);
    REQUIRE(re.exec("EXAMPLE.COM.evil", matches, REFlags::RE_FULL_MATCH) == RE_ERROR_NOMATCH);
  }

  SECTION("matches._size reflects RE_ERROR_NOMATCH on length-rejected match")
  {
    Regex re;
    REQUIRE(re.compile(R"(foo)"));
    REQUIRE(re.exec("foobar", matches, REFlags::RE_FULL_MATCH) == RE_ERROR_NOMATCH);
    REQUIRE(matches.size() == RE_ERROR_NOMATCH);
  }
}

TEST_CASE("DFA RE_FULL_MATCH applied at compile time", "[libts][DFA][full_match]")
{
  SECTION("trailing content rejected when DFA compiled with RE_FULL_MATCH")
  {
    DFA              dfa;
    std::string_view pattern = R"(example\.com)";
    REQUIRE(dfa.compile(pattern, REFlags::RE_FULL_MATCH) == 1);

    REQUIRE(dfa.match("example.com") == 0);
    REQUIRE(dfa.match("example.com.evil") == -1);
  }

  SECTION("multi-pattern DFA: RE_FULL_MATCH applies to all patterns")
  {
    std::vector<std::string_view> patterns = {R"(foo)", R"(bar)"};
    DFA                           dfa;
    REQUIRE(dfa.compile(patterns.data(), patterns.size(), REFlags::RE_FULL_MATCH) == 2);

    REQUIRE(dfa.match("foo") == 0);
    REQUIRE(dfa.match("bar") == 1);
    REQUIRE(dfa.match("foobar") == -1);
    REQUIRE(dfa.match("barbaz") == -1);
  }

  SECTION("DFA without RE_FULL_MATCH still permits trailing content (existing behavior)")
  {
    DFA dfa;
    REQUIRE(dfa.compile(R"(foo)") == 1);
    REQUIRE(dfa.match("foobar") == 0);
  }
}

// The anchoring policy is process-wide, so restore it around each test to keep
// them independent regardless of Catch2 ordering.
struct PolicyGateAnchoringGuard {
  int32_t _saved;
  explicit PolicyGateAnchoringGuard(int32_t enable) : _saved(Regex::policy_gate_anchoring)
  {
    Regex::policy_gate_anchoring = enable;
  }
  ~PolicyGateAnchoringGuard() { Regex::policy_gate_anchoring = _saved; }
};

TEST_CASE("Regex policy gate enforces whole-subject match when enabled", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{true};

  Regex r;
  REQUIRE(r.compile(R"(cdn\.example\.com)", 0, "test gate"));

  CHECK(r.exec("cdn.example.com"));
  CHECK_FALSE(r.exec("cdn.example.com.evil"));
  CHECK_FALSE(r.exec("prefix.cdn.example.com"));
}

TEST_CASE("Regex policy gate leaves matching unchanged when disabled", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{false};

  Regex r;
  REQUIRE(r.compile(R"(cdn\.example\.com)", 0, "test gate"));

  // The default must not change behavior for existing operator configurations.
  CHECK(r.exec("cdn.example.com"));
  CHECK(r.exec("cdn.example.com.evil"));
  CHECK(r.exec("prefix.cdn.example.com"));
}

TEST_CASE("Regex without a policy-gate label ignores the anchoring policy", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{true};

  // Only call sites that opt in are affected; every other Regex user is untouched.
  Regex r;
  REQUIRE(r.compile(R"(cdn\.example\.com)"));

  CHECK(r.exec("cdn.example.com"));
  CHECK(r.exec("cdn.example.com.evil"));
}

TEST_CASE("Regex policy gate preserves capture groups", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{true};

  // Guards the PCRE2 < 10.30 rewrite: the "(?:...)" wrapper must stay
  // non-capturing so group numbering is unchanged for callers doing
  // substitution (regex_map $1) or reading RegexMatches (ControlMatcher).
  Regex r;
  REQUIRE(r.compile(R"((cdn|www)\.example\.com)", 0, "test gate"));

  RegexMatches matches;
  REQUIRE(r.exec("www.example.com", matches) == 2);
  CHECK(matches[1] == "www");
  CHECK(r.exec("cdn.example.com", matches) == 2);
  CHECK(matches[1] == "cdn");
}

TEST_CASE("Regex policy gate backtracks through alternation", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{true};

  // A shorter alternative listed first must not shadow a longer one that spans
  // the whole subject. This is why the gate anchors via PCRE2 rather than by
  // length-checking the first match pcre2 happens to return.
  Regex r;
  REQUIRE(r.compile(R"(cdn\.example\.com|cdn\.example\.com\.edge)", 0, "test gate"));

  CHECK(r.exec("cdn.example.com"));
  CHECK(r.exec("cdn.example.com.edge"));
  CHECK_FALSE(r.exec("cdn.example.com.evil"));
}

TEST_CASE("Regex policy gate composes with case-insensitive matching", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{true};

  // map_with_referer compiles with RE_CASE_INSENSITIVE; the gate must add to
  // the caller's flags rather than replace them.
  Regex r;
  REQUIRE(r.compile(R"(CDN\.EXAMPLE\.COM)", RE_CASE_INSENSITIVE, "test gate"));

  CHECK(r.exec("cdn.example.com"));
  CHECK_FALSE(r.exec("cdn.example.com.evil"));
}

// Captures the anchor reports emitted while in scope, keeping the two kinds apart.
struct DiagCapture {
  static std::vector<std::string> captured;
  static std::vector<std::string> enforced;
  Regex::PolicyGateReportHandler  _saved;

  DiagCapture() : _saved(Regex::policy_gate_report_handler)
  {
    captured.clear();
    enforced.clear();
    Regex::policy_gate_report_handler = [](Regex::PolicyGateReport kind, std::string_view message) {
      if (kind == Regex::PolicyGateReport::ENFORCED) {
        enforced.emplace_back(message);
      } else {
        captured.emplace_back(message);
      }
    };
  }
  ~DiagCapture() { Regex::policy_gate_report_handler = _saved; }

  size_t
  count() const
  {
    return captured.size();
  }
  size_t
  enforced_count() const
  {
    return enforced.size();
  }
  std::string const &
  last() const
  {
    return captured.back();
  }
  std::string const &
  last_enforced() const
  {
    return enforced.back();
  }
};

std::vector<std::string> DiagCapture::captured;
std::vector<std::string> DiagCapture::enforced;

TEST_CASE("Regex warns when a policy-gate pattern is not a whole-subject match", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{0}; // not enforcing, so the operator gets a warning instead

  SECTION("unanchored gate pattern warns and names the site")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com)", 0, "url_sig excl_regex"));

    REQUIRE(diags.count() == 1);
    CHECK(diags.last().find("[regex-anchor]") != std::string::npos);
    CHECK(diags.last().find("url_sig excl_regex") != std::string::npos);
    CHECK(diags.last().find(R"(cdn\.example\.com)") != std::string::npos);
  }

  SECTION("start anchor alone still warns")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn\.example\.com)", 0, "test gate"));
    CHECK(diags.count() == 1);
  }

  SECTION("end anchor alone still warns")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 1);
  }

  // Anchors written into the pattern do suppress the report, but only when every
  // top-level alternative carries them.
  SECTION("pattern anchored at both ends does not warn")
  {
    // The form operators are told to use. Reporting it would name most rules in a
    // typical configuration, and a report that fires on the correct form is one that
    // gets ignored.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("trailing backslash-z does not warn")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn\.example\.com\z)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("backslash-A counts as a start anchor")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(\Acdn\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("alternation with every branch anchored does not warn")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^trusted\.example\.com$|^partner\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("alternation inside a group is one anchored alternative")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^(trusted|partner)\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("partially anchored alternation warns")
  {
    // The case a whole-pattern check misses. PCRE2 reports PCRE2_ANCHORED when every
    // branch is start anchored, and the pattern text ends in '$', so checking the last
    // character reads this as exact at both ends. It is not: the first branch has no
    // end anchor, which is why the check is per alternative.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^trusted\.example\.com|^partner\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 1);

    // The reason the warning is warranted.
    CHECK(r.exec("trusted.example.com.other.net/x"));
  }

  SECTION("alternation anchored at the end but not the start warns")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^trusted\.example\.com$|partner\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 1);
    CHECK(r.exec("x.partner.example.com"));
  }

  SECTION("an escaped anchor is a literal, not an anchor")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^price\$)", 0, "test gate"));
    CHECK(diags.count() == 1);
  }

  SECTION("an escaped pipe does not split alternatives")
  {
    // "^a\|b$" is one alternative matching the literal "a|b", fully anchored.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^a\|b$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("a pipe inside a character class does not split alternatives")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn[.|-]example$)", 0, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("a backtracking verb is not reasoned about")
  {
    // (*ACCEPT) can end the match before the trailing anchor is reached, so the
    // pattern is reported rather than cleared on the strength of its '$'.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn(*ACCEPT)\.example\.com$)", 0, "test gate"));
    CHECK(diags.count() == 1);
  }

  SECTION("RE_ANCHORED alone still warns, since the end is unconstrained")
  {
    // tls_bridge compiles with RE_ANCHORED today; it should still be told the
    // end is not required to be reached.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com)", RE_ANCHORED, "tls_bridge service"));
    CHECK(diags.count() == 1);
  }

  SECTION("RE_ANCHORED plus a written end anchor still warns")
  {
    // The flags and the pattern are not combined: a report is cleared by the pattern
    // being anchored at both ends, or by the caller asking for both. Uniform advice --
    // write "^...$" -- rather than a rule that depends on the call site's flags.
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com$)", RE_ANCHORED, "tls_bridge service"));
    CHECK(diags.count() == 1);
  }

  SECTION("RE_ANCHORED with the anchor written out does not warn")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(^cdn\.example\.com$)", RE_ANCHORED, "tls_bridge service"));
    CHECK(diags.count() == 0);
  }

  SECTION("caller already requiring a whole-subject match does not warn")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com)", RE_ANCHORED | RE_ENDANCHORED, "test gate"));
    CHECK(diags.count() == 0);
  }

  SECTION("pattern with no gate label never warns")
  {
    DiagCapture diags;
    Regex       r;
    REQUIRE(r.compile(R"(cdn\.example\.com)"));
    CHECK(diags.count() == 0);
  }
}

TEST_CASE("Regex policy gate enforcement is stricter than a trailing dollar", "[libts][Regex][policy_gate]")
{
  // A subject reaching a *_regex rule in cache.config, parent.config or splitdns.config
  // has been through unescapifyStr(), which decodes %0A into a real newline. '$' is
  // satisfied before that byte; PCRE2_ENDANCHORED is not.
  //
  // This is the accepted limitation of clearing '$' terminated patterns from the report:
  // an anchored rule is not reported, and can still change under enforcement for a
  // subject carrying a newline. The migration guidance states it rather than reporting
  // every anchored rule, which would name most rules in a configuration and train
  // operators to ignore the report.
  std::string_view const subject{"https://example.com/private/secret\n"};
  std::string_view const pattern{R"(^https?://example\.com/private/.*$)"};

  SECTION("matches with the policy off, and is not reported")
  {
    PolicyGateAnchoringGuard guard{0};
    DiagCapture              diags;
    Regex                    r;

    REQUIRE(r.compile(pattern, 0, "cache.config url_regex"));
    CHECK(r.exec(subject));
    CHECK(diags.count() == 0);
  }

  SECTION("does not match with the policy on")
  {
    PolicyGateAnchoringGuard guard{1};
    Regex                    r;

    REQUIRE(r.compile(pattern, 0, "cache.config url_regex"));
    CHECK_FALSE(r.exec(subject));
  }
}

TEST_CASE("Regex policy gate anchors every alternation branch", "[libts][Regex][policy_gate]")
{
  // The partially anchored alternation from the warning tests. Enforcement is applied
  // by PCRE2, not by inspecting the pattern, so the unanchored branch is covered too.
  PolicyGateAnchoringGuard guard{1};
  Regex                    r;

  REQUIRE(r.compile(R"(^trusted\.example\.com|^partner\.example\.com$)", 0, "test gate"));

  CHECK(r.exec("trusted.example.com"));
  CHECK(r.exec("partner.example.com"));
  CHECK_FALSE(r.exec("trusted.example.com.other.net/x"));
}

// The migration guidance in admin-guide/configuration/regex-best-practices tells an
// operator how to rewrite a reported pattern so enabling enforcement does not change
// which subjects the rule matches. A wrong recipe silently turns a deny rule inert or
// widens an exact one, so each documented rewrite is pinned here: the rewrite under
// enforcement must accept exactly what the original accepts today.
TEST_CASE("Regex policy gate documented rewrites preserve behavior", "[libts][Regex][policy_gate]")
{
  auto matches_the_same = [](std::string_view deployed, std::string_view rewrite, std::string_view subject) {
    bool before = false;
    bool after  = false;

    {
      PolicyGateAnchoringGuard guard{0};
      Regex                    r;

      REQUIRE(r.compile(deployed, 0, "test gate"));
      before = r.exec(subject);
    }
    {
      PolicyGateAnchoringGuard guard{1};
      Regex                    r;

      REQUIRE(r.compile(rewrite, 0, "test gate"));
      after = r.exec(subject);
    }
    return before == after;
  };

  // The documented rewrites preserve behavior for any subject without a newline, which
  // is the contract the guidance states. Newline-bearing subjects are pinned separately
  // below, as a known limitation rather than something the recipe handles.
  auto const preserved = [&matches_the_same](std::string_view deployed, std::string_view rewrite,
                                             std::vector<std::string> const &subjects) {
    for (auto const &subject : subjects) {
      CHECK(matches_the_same(deployed, rewrite, subject));
    }
  };

  SECTION("unanchored pattern gains .* at each end")
  {
    // "^.*\.pdf$" would be the tempting rewrite and is wrong -- it means "ends with
    // .pdf", so a rule covering "/report.pdf?v=2" would quietly stop firing.
    constexpr std::string_view deployed{R"(\.pdf)"};
    constexpr std::string_view rewrite{R"(^.*\.pdf.*$)"};

    preserved(deployed, rewrite, {"/report.pdf", "/report.pdf?v=2", "/a/report.pdf", "/x.pdf.bak", "/notes.txt", "/pdf/x", ""});

    // Dropping either ".*" changes the rule, in the direction that makes it inert.
    CHECK_FALSE(matches_the_same(deployed, R"(^.*\.pdf$)", "/report.pdf?v=2"));
    CHECK_FALSE(matches_the_same(deployed, R"(^\.pdf.*$)", "/report.pdf"));
  }

  SECTION("single-anchored patterns gain .* only at the open end")
  {
    preserved(R"(^cdn\.example\.com)", R"(^cdn\.example\.com.*$)",
              {"cdn.example.com", "cdn.example.com/x", "x.cdn.example.com", "cdn.example.com.net", "other.net"});
    preserved(R"(cdn\.example\.com$)", R"(^.*cdn\.example\.com$)",
              {"cdn.example.com", "x.cdn.example.com", "cdn.example.com.net", "other.net"});
  }

  SECTION("a pattern anchored at both ends needs no rewrite")
  {
    // It is reported because the report covers every gate rule, not because it is
    // wrong, so the guidance says to leave these alone.
    preserved(R"(^cdn\.example\.com$)", R"(^cdn\.example\.com$)",
              {"cdn.example.com", "cdn.example.com/x", "x.cdn.example.com", "cdn.example.com.net", "other.net"});
    preserved(R"(^https?://example\.com/private/.*$)", R"(^https?://example\.com/private/.*$)",
              {"https://example.com/private/secret", "https://example.com/private/a/b", "https://example.com/public/x"});
  }

  SECTION("a subject containing a newline is the documented limitation")
  {
    // A %0A in a request URL is decoded by unescapifyStr() before the *_regex rules in
    // cache.config, parent.config and splitdns.config are matched, and neither "." nor
    // "$" treats a newline as an ordinary byte. So enforcement can change these, which
    // is why the guidance says to check such rules individually rather than claiming the
    // rewrites cover them.
    CHECK_FALSE(matches_the_same(R"(\.pdf)", R"(^.*\.pdf.*$)", "/a\nb/report.pdf"));
    CHECK_FALSE(matches_the_same(R"(^cdn\.example\.com$)", R"(^cdn\.example\.com$)", "cdn.example.com\n"));
  }
}

TEST_CASE("Regex reports informationally when the anchoring policy is enforcing", "[libts][Regex][policy_gate]")
{
  PolicyGateAnchoringGuard guard{1};

  SECTION("an anchored gate pattern is recorded, not warned about")
  {
    // Enforcing makes the pattern safe, so this is not a warning. It is still reported,
    // so a gate rule added long after the migration is named rather than silently going
    // inert.
    DiagCapture diags;
    Regex       r;

    REQUIRE(r.compile(R"(cdn\.example\.com)", 0, "test gate"));

    CHECK(diags.count() == 0); // nothing at warning severity
    REQUIRE(diags.enforced_count() == 1);
    CHECK(diags.last_enforced().find("[regex-anchor]") != std::string::npos);
    CHECK(diags.last_enforced().find("test gate") != std::string::npos);
    CHECK(diags.last_enforced().find("anchored to the whole subject") != std::string::npos);

    CHECK_FALSE(r.exec("cdn.example.com.evil"));
  }

  SECTION("a caller already requiring a whole-subject match is not reported")
  {
    // The policy changed nothing for it, so there is nothing to record.
    DiagCapture diags;
    Regex       r;

    REQUIRE(r.compile(R"(cdn\.example\.com)", RE_ANCHORED | RE_ENDANCHORED, "test gate"));

    CHECK(diags.count() == 0);
    CHECK(diags.enforced_count() == 0);
  }

  SECTION("a pattern with no gate label is never reported")
  {
    DiagCapture diags;
    Regex       r;

    REQUIRE(r.compile(R"(cdn\.example\.com)"));

    CHECK(diags.count() == 0);
    CHECK(diags.enforced_count() == 0);
  }
}

// Regression: RE_ANCHORED | RE_ENDANCHORED on an alternation where a shorter
// alternative is a prefix of a longer one must backtrack to the longer alt
// when only the longer alt spans the full subject. On modern PCRE2 this is
// handled by the native PCRE2_ENDANCHORED flag; on PCRE2 < 10.30 the pattern
// is rewritten to "(?:pattern)\z" so pcre2 does the same backtracking. A
// naive post-match length check on the first successful pcre2_match would
// stop at the shorter alt and incorrectly report no match.
TEST_CASE("Regex end-anchor with alternation", "[libts][Regex]")
{
  Regex r;
  REQUIRE(r.compile(R"(cdn\.example\.com|cdn\.example\.com\.edge)", RE_ANCHORED | RE_ENDANCHORED) == true);

  RegexMatches matches;
  CHECK(r.exec("cdn.example.com", matches) > 0);      // shorter alt spans fully
  CHECK(r.exec("cdn.example.com.edge", matches) > 0); // longer alt spans fully -- requires backtracking
  CHECK(r.exec("cdn.example.com.evil", matches) == RE_ERROR_NOMATCH);
  CHECK(r.exec("cdn.example.com.evil.com", matches) == RE_ERROR_NOMATCH);
  CHECK(r.exec("prefix.cdn.example.com", matches) == RE_ERROR_NOMATCH);
}

// pcre2_code_copy() copies the compiled pattern but not the machine code the JIT produced
// for it, because that code is position dependent. A copy that is not passed back through
// pcre2_jit_compile() therefore matches on the interpreter: the same answers, far more
// slowly, and under a different set of resource limits, so a subject one of them reports
// as too expensive the other quietly matches.
//
// The subject below is sized past the JIT engine's stack bound for this pattern, which is
// what makes the two engines disagree. The assertion is that a copy answers the same as
// its original, whatever that answer is, so the test needs no knowledge of whether this
// build has a JIT.
TEST_CASE("Regex copies answer the same as their original", "[libts][Regex][copy]")
{
  Regex original;
  REQUIRE(original.compile(R"(^/alpha/bravo/[?]((?!action=(newsfeed|calendar|contacts|notepad)).)*$)"));

  std::string subject{"/alpha/bravo/?"};
  subject.append(256 * 1024, 'x');

  RegexMatches original_matches;
  int const    original_rc = original.exec(subject, original_matches);
  CAPTURE(original_rc);

  SECTION("copy constructor")
  {
    Regex        copy(original);
    RegexMatches matches;
    int const    rc = copy.exec(subject, matches);
    CAPTURE(rc);
    CHECK(rc == original_rc);
  }

  SECTION("copy assignment")
  {
    Regex copy;
    REQUIRE(copy.compile("unrelated"));
    copy = original;

    RegexMatches matches;
    int const    rc = copy.exec(subject, matches);
    CAPTURE(rc);
    CHECK(rc == original_rc);
  }

  SECTION("a copy of a copy")
  {
    Regex        first(original);
    Regex        second(first);
    RegexMatches matches;
    int const    rc = second.exec(subject, matches);
    CAPTURE(rc);
    CHECK(rc == original_rc);
  }

  SECTION("a copy still matches what the original matches")
  {
    Regex             copy(original);
    std::string const ordinary{"/alpha/bravo/?action=weather"};

    RegexMatches original_ordinary;
    RegexMatches copy_ordinary;
    CHECK(original.exec(ordinary, original_ordinary) == copy.exec(ordinary, copy_ordinary));
  }
}

namespace
{
// Whether a match on this pattern runs JIT code. PCRE2 consults the JIT stack only
// then, so a test about the stack must skip otherwise: without JIT code there is no
// stack bound to assert on. pcre2_jit_compile() fails when PCRE2 has no JIT, cannot get
// executable memory, or meets an item the JIT does not support, so its result is a per
// pattern answer for this host, which the library-wide probes are not. The exception is
// a pattern starting with (*NO_JIT), which compiles without error and gets no JIT code,
// so do not pass one. Call this from the test thread only; Catch2 assertions are not
// thread safe.
bool
pattern_has_jit(char const *pattern)
{
  int         errnum    = 0;
  PCRE2_SIZE  erroffset = 0;
  pcre2_code *code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern), PCRE2_ZERO_TERMINATED, 0, &errnum, &erroffset, nullptr);

  // A typo in a pattern must fail the test rather than turn into a SKIP.
  REQUIRE(code != nullptr);

  int const rc = pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);

  pcre2_code_free(code);
  return rc == 0;
}
} // namespace

// A pattern that backtracks once per character must fail cleanly rather than run
// the thread out of stack. A regex engine that recurses on the machine stack crashes
// the server on a long enough subject; PCRE2 must report an error instead.
TEST_CASE("Regex reports resource exhaustion rather than crashing", "[libts][Regex][limits]")
{
  // Only the JIT path has a bound to exhaust here. PCRE2's interpreter keeps its
  // backtracking frames on the heap, so it matches this subject rather than running
  // out of anything, and there is no resource error to assert.
  char const *const pattern = R"(^/alpha/bravo/[?]((?!action=(newsfeed|calendar|contacts|notepad)).)*$)";
  if (!pattern_has_jit(pattern)) {
    SKIP("PCRE2 has no JIT for this pattern, so there is no stack bound to exhaust");
  }

  Regex re;
  REQUIRE(re.compile(pattern));

  // This pattern starts failing at roughly 43KiB of subject against a 1MiB JIT
  // stack, measured identically on x86_64 and arm64. Smaller JIT frames get more
  // subject out of the same stack and so push that threshold up; 256KiB keeps a
  // six times margin against that.
  std::string subject{"/alpha/bravo/?"};
  subject.append(256 * 1024, 'x');

  RegexMatches matches;
  int const    rc = re.exec(subject, matches);
  CAPTURE(rc);

  REQUIRE(rc == PCRE2_ERROR_JIT_STACKLIMIT);

  // The paired positive control, and the only part of this case that can tell a
  // 1MiB stack from PCRE2's 32KiB fallback: 256KiB overruns both bounds, so every
  // assertion above also holds with no JIT stack assigned. 10,000 is seven
  // times over the fallback's bound and four times under the 1MiB stack's. Neither
  // bound pins 1MiB itself; this case only requires a maximum between roughly
  // 240KB and 6MB.
  std::string smaller{"/alpha/bravo/?"};
  smaller.append(10000, 'x');

  RegexMatches small_matches;
  int const    small_rc = re.exec(smaller, small_matches);
  CAPTURE(small_rc);

  REQUIRE(small_rc > 0);
}

namespace
{
// A subject the deep pattern below backtracks through once per character.
//
// At 40 bytes of JIT stack per character the longest of these needs about 223KiB: seven
// times what PCRE2's 32KiB fallback resolves, and under a quarter of the 1MiB stack.
// Each thread gets its own length and its own content, so no two threads are matching
// identical bytes.
std::string
stack_hungry_subject(int thread_index)
{
  std::string subject(5000 + thread_index * 100, 'a');

  subject[11 + thread_index] = 'b';
  return subject;
}

// How many times each round of the concurrency case matches the hit. A match limit that
// leaks between threads shows only when one thread changes it between another thread
// setting its own and matching, a window of a few nanoseconds on an optimized build, so
// each round gives it many chances to land.
constexpr int HITS_PER_ROUND = 64;

// The matches each round of the concurrency case performs on a thread whose match limit is
// never reached: HITS_PER_ROUND hits that must each yield the same three captures, a
// miss that must stay a miss, and a deep subject that overruns PCRE2's 32KiB fallback
// stack. Returns false on the first disagreement, so a caller counts rounds that went
// wrong rather than individual assertions.
bool
concurrent_match_round(Regex const &re_captures, Regex const &re_deep, std::string const &hit, std::string const &miss,
                       std::string const &deep, Regex::Options const &opts)
{
  for (int k = 0; k < HITS_PER_ROUND; ++k) {
    RegexMatches matches;
    if (re_captures.exec(hit, matches, 0, opts) != 4 || matches[1] != "alpha" || matches[2] != "42" || matches[3] != "tail") {
      return false;
    }
  }

  RegexMatches no_matches;
  if (re_captures.exec(miss, no_matches, 0, opts) != RE_ERROR_NOMATCH) {
    return false;
  }

  // On a JIT build, matching all of it shows a stack larger than the fallback ran.
  RegexMatches deep_matches;
  if (re_deep.exec(deep, deep_matches, 0, opts) <= 0 || deep_matches[0].size() != deep.size()) {
    return false;
  }

  return true;
}

// The hit takes more than one match limit step on either engine, so a limit of 1 stops it.
constexpr uint32_t HIT_STOPPING_MATCH_LIMIT = 1;

// Far above what any match in the concurrency case takes, while still a non-default option.
constexpr uint32_t NEVER_REACHED_MATCH_LIMIT = 100000000;

// The round a thread whose limit is HIT_STOPPING_MATCH_LIMIT performs instead: each of
// HITS_PER_ROUND hits must stop at the limit.
bool
limited_match_round(Regex const &re_captures, std::string const &hit, Regex::Options const &opts)
{
  for (int k = 0; k < HITS_PER_ROUND; ++k) {
    RegexMatches matches;
    if (re_captures.exec(hit, matches, 0, opts) != PCRE2_ERROR_MATCHLIMIT) {
      return false;
    }
  }
  return true;
}

// Holds each thread that calls arrive_and_wait() until the expected number of threads
// have, then releases them together, and can be reused for the next round. It stands in
// for std::barrier, which is missing from the libstdc++ before GCC 11 that some CI builds use.
class RoundBarrier
{
public:
  explicit RoundBarrier(int threads) : _threads(threads) {}

  void
  arrive_and_wait()
  {
    std::unique_lock lock{_mutex};
    uint64_t const   round = _round;

    if (++_arrived == _threads) {
      _arrived = 0;
      ++_round;
      _released.notify_all();
      return;
    }
    _released.wait(lock, [&] { return _round != round; });
  }

private:
  std::mutex              _mutex;
  std::condition_variable _released;
  int const               _threads;     ///< Arrivals that complete a round.
  int                     _arrived = 0; ///< Threads that have arrived in the current round.
  uint64_t                _round   = 0; ///< Rounds completed, so a waiter can tell its round ended.
};

} // namespace

// The header promises that exec() may be called concurrently on one instance. Every thread
// must reach the verdict its own options call for, whatever the other threads pass.
//
// Four threads match with the default options and two with a limit that is never reached;
// both must match. The other two use a limit too small for the hit and must get
// PCRE2_ERROR_MATCHLIMIT. A limit that reached another thread's match, in either direction,
// fails the case.
//
// The deep subjects are longer than PCRE2's 32KiB fallback stack can resolve, so on a JIT
// build this also fails if a thread's match context loses its 1MiB JIT stack, whether that
// is the thread's default context or the copy that non-default options match through.
// Without a JIT the interpreter resolves them either way, so only the concurrency half of
// this case carries over to such a build.
//
// Every round starts at a barrier, so all eight threads are alive for the whole case and
// each round's matches start together on every thread. The test is deterministic when the
// stacks are distinct, but it does not prove that they are: one stack shared by the threads
// corrupts a result only when two deep matches touch the same frames at once, which the
// barrier makes likely but cannot force. The same holds for a limit shared across threads.
// ThreadSanitizer does not see the stack writes, because they come from sljit code.
TEST_CASE("Regex matches concurrently on one instance", "[libts][Regex][threads]")
{
  Regex re_captures;
  REQUIRE(re_captures.compile(R"(^/([a-z]+)/([0-9]+)/(.*)$)"));

  Regex re_deep;
  REQUIRE(re_deep.compile(R"(^(?:(a)|(b))+$)"));

  constexpr int THREADS    = 8;
  constexpr int ITERATIONS = 2000;

  std::string const hit{"/alpha/42/tail"};
  std::string const miss{"/Alpha/xx/tail"};

  std::atomic<int> failures{0};
  RoundBarrier     round_start{THREADS};

  std::vector<std::thread> threads;
  threads.reserve(THREADS);
  for (int i = 0; i < THREADS; ++i) {
    threads.emplace_back([&, i]() {
      std::string const deep    = stack_hungry_subject(i);
      bool const        limited = (i % 4) == 2;
      Regex::Options    opts;

      if (limited) {
        opts.match_limit = HIT_STOPPING_MATCH_LIMIT;
      } else if ((i % 4) == 0) {
        opts.match_limit = NEVER_REACHED_MATCH_LIMIT;
      }

      for (int n = 0; n < ITERATIONS; ++n) {
        // Unconditional, so a failing round cannot leave the other threads waiting.
        round_start.arrive_and_wait();
        bool const ok = limited ? limited_match_round(re_captures, hit, opts) :
                                  concurrent_match_round(re_captures, re_deep, hit, miss, deep, opts);
        if (!ok) {
          ++failures;
        }
      }
    });
  }

  for (auto &t : threads) {
    t.join();
  }

  CHECK(failures.load() == 0);
}

TEST_CASE("Regex RE_NEVER_UTF refuses an inline (*UTF) only where it is asked for", "[libts][Regex]")
{
  // Both halves matter. The first is what the records lookup wants: a pattern from an
  // unauthenticated caller cannot switch the engine into UTF mode. The second is why the flag is
  // opt-in rather than applied to every compile -- (*UTF) is documented for operator-written
  // patterns in admin-guide/configuration/regex-best-practices, and making it a compile error
  // everywhere would break a configuration that is using it today.
  std::string error;
  int         offset = 0;

  // The message and offset are asserted, not merely the failure: "error is non-empty" is satisfied
  // by any rejection, including ones that have nothing to do with the flag.
  Regex refused;
  CHECK(refused.compile("(*UTF)proxy\\.config\\..*", error, offset, RE_CASE_INSENSITIVE | RE_UNANCHORED | RE_NEVER_UTF) == false);
  CHECK(error == "using UTF is disabled by the application");
  CHECK(offset == 6);

  Regex allowed;
  REQUIRE(allowed.compile("(*UTF)proxy\\.config\\..*", error, offset, RE_CASE_INSENSITIVE | RE_UNANCHORED) == true);

  RegexMatches matches;
  CHECK(allowed.exec("proxy.config.diags.debug.enabled", matches) > 0);

  // The flag rejects the verb, not every pattern, so an ordinary one still compiles with it set.
  Regex ordinary;
  REQUIRE(ordinary.compile("proxy\\.config\\..*", error, offset, RE_CASE_INSENSITIVE | RE_UNANCHORED | RE_NEVER_UTF) == true);
  CHECK(ordinary.exec("proxy.config.diags.debug.enabled", matches) > 0);
}

TEST_CASE("Regex::Options cap of 50,000 leaves undecided what the default resolves", "[libts][Regex][Options]")
{
  // The records lookup matches each name under a 50,000 step cap, and counts a name it could not
  // decide rather than dropping it. That only means something if the cap actually changes the
  // outcome, so the pattern and subject are chosen to sit between the two bounds. Measured against
  // PCRE2 10.47, two sequential ".*" proving no match over a 400 character subject costs about
  // 70,000 steps: past the 50,000 installed here, so a capped match abandons the subject and
  // reports RE_ERROR_MATCHLIMIT, and far short of PCRE2's compiled-in 10,000,000 default, so a
  // default match resolves the same subject to an ordinary NOMATCH. With a pattern that exceeded
  // both bounds every case would return -47 and the test would pass with no cap applied at all.
  Regex re;
  REQUIRE(re.compile(R"(^.*.*[~=])"));

  std::string const subject(400, 'x');

  Regex::Options capped;
  capped.match_limit = 50000;

  RegexMatches matches;
  CHECK(re.exec(subject, matches, 0, capped) == RE_ERROR_MATCHLIMIT);
  CHECK(re.exec(subject, matches, 0, Regex::Options{}) == RE_ERROR_NOMATCH);
  CHECK(re.exec(subject, matches, 0) == RE_ERROR_NOMATCH);

  // The capped options are a value, so using them again applies the same cap.
  CHECK(re.exec(subject, matches, 0, capped) == RE_ERROR_MATCHLIMIT);
}
