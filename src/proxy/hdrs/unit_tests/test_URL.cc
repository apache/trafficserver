/** @file

   Catch-based unit tests for URL

   @section license License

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

#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "proxy/hdrs/URL.h"
#include "tscore/CryptoHash.h"

TEST_CASE("ValidateURL", "[proxy][validurl]")
{
  struct Test {
    const char *const text;
    bool              valid;
  };

  static const std::vector<Test> http_validate_hdr_field_test_case = {
    {"yahoo",                                               true },
    {"yahoo.com",                                           true },
    {"yahoo.wow.com",                                       true },
    {"yahoo.wow.much.amaze.com",                            true },
    {"209.131.52.50",                                       true },
    {"192.168.0.1",                                         true },
    {"localhost",                                           true },
    {"3ffe:1900:4545:3:200:f8ff:fe21:67cf",                 true },
    {"fe80:0:0:0:200:f8ff:fe21:67cf",                       true },
    {"fe80::200:f8ff:fe21:67cf",                            true },
    {"<svg onload=alert(1)>",                               false}, // Sample host header XSS attack
    {"jlads;f8-9349*(D&F*D(234jD*(FSD*(VKLJ#(*$@()#$)))))", false},
    {"\"\t\n",                                              false},
    {"!@#$%^ &*(*&^%$#@#$%^&*(*&^%$#))",                    false},
    {":):(:O!!!!!!",                                        false}
  };

  auto i = GENERATE(from_range(http_validate_hdr_field_test_case));
  CAPTURE(i.text, i.valid);
  CHECK(validate_host_name({i.text}) == i.valid);
}

TEST_CASE("Validate Scheme", "[proxy][validscheme]")
{
  struct Test {
    std::string_view text;
    bool             valid;
  };

  static const std::vector<Test> scheme_test_cases = {
    {"http",       true },
    {"https",      true },
    {"example",    true },
    {"example.",   true },
    {"example++",  true },
    {"example--.", true },
    {"http+unix",  true },
    {"https+unix", true },
    {"++example",  false},
    {"--example",  false},
    {".example",   false},
    {"example://", false}
  };

  auto i = GENERATE(from_range(scheme_test_cases));
  CAPTURE(i.text, i.valid);
  CHECK(validate_scheme(i.text) == i.valid);
}

namespace UrlImpl
{
bool url_is_strictly_compliant(const char *start, const char *end);
bool url_is_mostly_compliant(const char *start, const char *end);
} // namespace UrlImpl
using namespace UrlImpl;

TEST_CASE("ParseRulesStrictURI", "[proxy][parseuri]")
{
  struct Test {
    const char *const uri;
    bool              valid;
  };

  static const std::vector<Test> http_strict_uri_parsing_test_case = {
    {"//index.html",                  true },
    {"/home",                         true },
    {"/path/data?key=value#id",       true },
    {"/ABCDEFGHIJKLMNOPQRSTUVWXYZ",   true },
    {"/abcdefghijklmnopqrstuvwxyz",   true },
    {"/abcde fghijklmnopqrstuvwxyz",  false},
    {"/abcde\tfghijklmnopqrstuvwxyz", false},
    {"/abcdefghijklmnopqrstuvwxyz",  false},
    {"/0123456789",                   true },
    {":/?#[]@",                       true },
    {"!$&'()*+,;=",                   true },
    {"-._~",                          true },
    {"%",                             true },
    {"\n",                            false},
    {"\"",                            false},
    {"<",                             false},
    {">",                             false},
    {"\\",                            false},
    {"^",                             false},
    {"`",                             false},
    {"{",                             false},
    {"|",                             false},
    {"}",                             false},
    {"é",                            false}
  };

  auto i = GENERATE(from_range(http_strict_uri_parsing_test_case));
  CAPTURE(i.uri, i.valid);
  CHECK(url_is_strictly_compliant(i.uri, i.uri + strlen(i.uri)) == i.valid);
}

TEST_CASE("ParseRulesMostlyStrictURI", "[proxy][parseuri]")
{
  struct Test {
    const char *const uri;
    bool              valid;
  };

  static const std::vector<Test> http_mostly_strict_uri_parsing_test_case = {
    {"//index.html",                  true },
    {"/home",                         true },
    {"/path/data?key=value#id",       true },
    {"/ABCDEFGHIJKLMNOPQRSTUVWXYZ",   true },
    {"/abcdefghijklmnopqrstuvwxyz",   true },
    {"/abcde fghijklmnopqrstuvwxyz",  false},
    {"/abcde\tfghijklmnopqrstuvwxyz", false},
    {"/abcdefghijklmnopqrstuvwxyz",  false},
    {"/0123456789",                   true },
    {":/?#[]@",                       true },
    {"!$&'()*+,;=",                   true },
    {"-._~",                          true },
    {"%",                             true },
    {"\n",                            false},
    {"\"",                            true },
    {"<",                             true },
    {">",                             true },
    {"\\",                            true },
    {"^",                             true },
    {"`",                             true },
    {"{",                             true },
    {"|",                             true },
    {"}",                             true },
    {"é",                            false}
  }; // Non-printable ascii

  auto i = GENERATE(from_range(http_mostly_strict_uri_parsing_test_case));
  CAPTURE(i.uri, i.valid);
  CHECK(url_is_mostly_compliant(i.uri, i.uri + strlen(i.uri)) == i.valid);
}

namespace
{
// The isspace()/isprint() pair that url_is_mostly_compliant replaced, kept as
// the reference so this compares old behavior against new instead of restating
// the new range test. Bytes are passed as unsigned char; the original passed a
// plain char, which is undefined for the negative values every byte >= 0x80
// produces. In the C locale, which ATS never leaves (nothing in the tree calls
// setlocale), this accepts exactly 0x21..0x7E.
bool
url_mostly_compliant_reference(const char *start, const char *end)
{
  for (const char *p = start; p < end; ++p) {
    unsigned char const c = static_cast<unsigned char>(*p);
    if (std::isspace(c) || !std::isprint(c)) {
      return false;
    }
  }
  return true;
}
} // namespace

TEST_CASE("MostlyCompliantVsScalar", "[proxy][parseuri]")
{
  // The auto-vectorized url_is_mostly_compliant must agree with the libc pair
  // it replaced for every input. Exhaustively inject each of the 256 byte values
  // at each position across lengths 1..40, which span a sub-vector target, a
  // whole vector, and the scalar remainder for both 128- and 256-bit builds.
  char buf[64];
  int  mismatches = 0, first_len = 0, first_pos = 0, first_byte = 0;

  for (int len = 1; len <= 40; ++len) {
    for (int pos = 0; pos < len; ++pos) {
      for (int b = 0; b < 256; ++b) {
        memset(buf, 'a', len); // 'a' (0x61) is compliant
        buf[pos]        = static_cast<char>(b);
        bool const got  = url_is_mostly_compliant(buf, buf + len);
        bool const want = url_mostly_compliant_reference(buf, buf + len);
        if (got != want) {
          if (mismatches == 0) {
            first_len  = len;
            first_pos  = pos;
            first_byte = b;
          }
          ++mismatches;
        }
      }
    }
  }
  CAPTURE(mismatches, first_len, first_pos, first_byte);
  CHECK(mismatches == 0);

  // Boundary extremes at every length: all-0x7E accepts, all-0x7F rejects.
  for (int len = 0; len <= 40; ++len) {
    memset(buf, 0x7E, len);
    CHECK(url_is_mostly_compliant(buf, buf + len) == true);
    if (len > 0) {
      memset(buf, 0x7F, len);
      CHECK(url_is_mostly_compliant(buf, buf + len) == false);
    }
  }
}

struct url_parse_test_case {
  const std::string input_uri;
  const std::string expected_printed_url;
  const bool        verify_host_characters;
  const std::string expected_printed_url_regex;
  const bool        is_valid;
  const bool        is_valid_regex;
};

constexpr bool IS_VALID               = true;
constexpr bool VERIFY_HOST_CHARACTERS = true;

// clang-format off
std::vector<url_parse_test_case> url_parse_test_cases = {
  {
    "///dir////index.html",
    "/dir////index.html",
    VERIFY_HOST_CHARACTERS,
    "/dir////index.html",
    IS_VALID,
    IS_VALID
  },
  {
    "/index.html",
    "/index.html",
    VERIFY_HOST_CHARACTERS,
    "/index.html",
    IS_VALID,
    IS_VALID
  },
  {
    "//index.html",
    "/index.html",
    VERIFY_HOST_CHARACTERS,
    "/index.html",
    IS_VALID,
    IS_VALID
  },
  {
    // The following scheme-only URI is technically valid per the spec, but we
    // have historically returned this as invalid and I'm not comfortable
    // changing it in case something depends upon this behavior. Besides, a
    // scheme-only URI is probably not helpful to us nor something likely
    // Traffic Server will see.
    "http://",
    "",
    VERIFY_HOST_CHARACTERS,
    "",
    !IS_VALID,
    !IS_VALID
  },
  {
    "https:///",
    "https:///",
    VERIFY_HOST_CHARACTERS,
    "https:///",
    IS_VALID,
    IS_VALID
  },
  {
    // RFC 3986 section-3: When authority is not present, the path cannot begin
    // with two slash characters ("//"). We have historically allowed this,
    // however, and will continue to do so.
    "https:////",
    "https:///",
    VERIFY_HOST_CHARACTERS,
    "https:///",
    IS_VALID,
    IS_VALID
  },
  {
    // By convention, our url_print() function adds a path of '/' at the end of
    // URLs that have no path, query, or fragment after the authority.
    "mailto:Test.User@example.com",
    "mailto:Test.User@example.com/",
    VERIFY_HOST_CHARACTERS,
    "mailto:Test.User@example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    "mailto:Test.User@example.com:25",
    "mailto:Test.User@example.com:25/",
    VERIFY_HOST_CHARACTERS,
    "mailto:Test.User@example.com:25/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com//",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://127.0.0.1",
    "https://127.0.0.1/",
    VERIFY_HOST_CHARACTERS,
    "https://127.0.0.1/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://[::1]",
    "https://[::1]/",
    VERIFY_HOST_CHARACTERS,
    "https://[::1]/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://127.0.0.1/",
    "https://127.0.0.1/",
    VERIFY_HOST_CHARACTERS,
    "https://127.0.0.1/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com:8888",
    "https://www.example.com:8888/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com:8888/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com:8888/",
    "https://www.example.com:8888/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com:8888/",
    IS_VALID,
    IS_VALID
  },
  {
    // Maximum value that fits in the 16-bit port field; preserved verbatim.
    "https://www.example.com:65535/",
    "https://www.example.com:65535/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com:65535/",
    IS_VALID,
    IS_VALID
  },
  {
    // One past the 16-bit boundary: the port is rejected and the URL is
    // emitted with no explicit port so default-port logic applies.
    "https://www.example.com:65536/",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    // Five-digit value above the 16-bit range.
    "https://www.example.com:99999/",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    // Six-digit value whose low 16 bits coincide with a well-known port (80);
    // must not be silently retained as if the user had asked for that port.
    "https://www.example.com:131152/",
    "https://www.example.com/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path",
    "https://www.example.com/a/path",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com//a/path",
    "https://www.example.com/a/path",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path",
    IS_VALID,
    IS_VALID
  },

  // Technically a trailing '?' with an empty query string is valid, but we
  // drop the '?'. The parse_regex, however, makes no distinction between
  // query, fragment, and path components so it does not cut it out.
  {
    "https://www.example.com/a/path?",
    "https://www.example.com/a/path",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?",
    IS_VALID,
    IS_VALID},
  {
    "https://www.example.com/a/path?name=value",
    "https://www.example.com/a/path?name=value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?name=value",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path?name=/a/path/value",
    "https://www.example.com/a/path?name=/a/path/value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?name=/a/path/value",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path?name=/a/path/value;some=other_value",
    "https://www.example.com/a/path?name=/a/path/value;some=other_value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?name=/a/path/value;some=other_value",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path?name=/a/path/value;some=other_value/",
    "https://www.example.com/a/path?name=/a/path/value;some=other_value/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?name=/a/path/value;some=other_value/",
    IS_VALID,
    IS_VALID
  },

  // Again, URL::parse drops a final '?'.
  {
    "https://www.example.com?",
    "https://www.example.com",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com?/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com?name=value",
    "https://www.example.com?name=value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com?name=value/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com?name=value/",
    "https://www.example.com?name=value/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com?name=value/",
    IS_VALID,
    IS_VALID
  },

  // URL::parse also drops the final '#'.
  {
    "https://www.example.com#",
    "https://www.example.com",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com#/",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com#some=value",
    "https://www.example.com#some=value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com#some=value/",
    IS_VALID,
    IS_VALID},
  {
    "https://www.example.com/a/path#",
    "https://www.example.com/a/path",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path#",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path#some=value",
    "https://www.example.com/a/path#some=value",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path#some=value",
    IS_VALID,
    IS_VALID
  },
  {
    // Note that this final '?' is not for a query parameter but is a part of
    // the fragment.
    "https://www.example.com/a/path#some=value?",
    "https://www.example.com/a/path#some=value?",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path#some=value?",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path#some=value?with_question",
    "https://www.example.com/a/path#some=value?with_question",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path#some=value?with_question",
    IS_VALID,
    IS_VALID
  },
  {
    "https://www.example.com/a/path?name=value?_with_question#some=value?with_question/",
    "https://www.example.com/a/path?name=value?_with_question#some=value?with_question/",
    VERIFY_HOST_CHARACTERS,
    "https://www.example.com/a/path?name=value?_with_question#some=value?with_question/",
    IS_VALID,
    IS_VALID
  },

  // The following are some examples of strings we expect from regex_map in
  // remap.config.  The "From" portion, which are regular expressions, are
  // often not parsible by URL::parse but are by URL::parse_regex, which is the
  // purpose of its existence.
  {
    R"(http://(.*)?reactivate\.mail\.yahoo\.com/)",
    "",
    VERIFY_HOST_CHARACTERS,
    R"(http://(.*)?reactivate\.mail\.yahoo\.com/)",
    !IS_VALID,
    IS_VALID
  },
  {
    // The following is an example of a "To" URL in a regex_map line. We'll
    // first verify that the '$' is flagged as invalid for a host in this case.
    "http://$1reactivate.real.mail.yahoo.com/",
    "http://$1reactivate.real.mail.yahoo.com/",
    VERIFY_HOST_CHARACTERS,
    "http://$1reactivate.real.mail.yahoo.com/",
    !IS_VALID,
    IS_VALID
  },
  {
    // Same as above, but this time we pass in !VERIFY_HOST_CHARACTERS. This is
    // how RemapConfig will call this parse() function.
    "http://$1reactivate.real.mail.yahoo.com/",
    "http://$1reactivate.real.mail.yahoo.com/",
    !VERIFY_HOST_CHARACTERS,
    "http://$1reactivate.real.mail.yahoo.com/",
    IS_VALID,
    IS_VALID
  }
};
// clang-format on

constexpr bool URL_PARSE       = true;
constexpr bool URL_PARSE_REGEX = false;

/** Test the specified url.parse function.
 *
 * URL::parse and URL::parse_regex should behave the same. This function
 * performs the same behavior for each.
 *
 * @param[in] test_case The test case specification to run.
 *
 * @param[in] parse_function Whether to run parse() or
 * parse_regex().
 */
void
test_parse(url_parse_test_case const &test_case, bool parse_function)
{
  URL      url;
  HdrHeap *heap = new_HdrHeap();
  url.create(heap);
  ParseResult result = ParseResult::OK;
  if (parse_function == URL_PARSE) {
    if (test_case.verify_host_characters) {
      result = url.parse(test_case.input_uri);
    } else {
      result = url.parse_no_host_check(test_case.input_uri);
    }
  } else if (parse_function == URL_PARSE_REGEX) {
    result = url.parse_regex(test_case.input_uri);
  }
  bool expected_is_valid = test_case.is_valid;
  if (parse_function == URL_PARSE_REGEX) {
    expected_is_valid = test_case.is_valid_regex;
  }
  if (expected_is_valid && result != ParseResult::DONE) {
    std::printf("Parse URI: \"%s\", expected it to be valid but it was parsed invalid (%d)\n", test_case.input_uri.c_str(),
                static_cast<int>(result));
    CHECK(false);
  } else if (!expected_is_valid && result != ParseResult::ERROR) {
    std::printf("Parse URI: \"%s\", expected it to be invalid but it was parsed valid (%d)\n", test_case.input_uri.c_str(),
                static_cast<int>(result));
    CHECK(false);
  }
  if (result == ParseResult::DONE) {
    char buf[1024];
    int  index  = 0;
    int  offset = 0;
    url.print(buf, sizeof(buf), &index, &offset);
    std::string printed_url{buf, static_cast<size_t>(index)};
    if (parse_function == URL_PARSE) {
      CHECK(test_case.expected_printed_url == printed_url);
      CHECK(test_case.expected_printed_url.size() == printed_url.size());
    } else if (parse_function == URL_PARSE_REGEX) {
      CHECK(test_case.expected_printed_url_regex == printed_url);
      CHECK(test_case.expected_printed_url_regex.size() == printed_url.size());
    }
  }
  heap->destroy();
}

TEST_CASE("UrlParse", "[proxy][parseurl]")
{
  auto test_case = GENERATE(from_range(url_parse_test_cases));
  CAPTURE(test_case.input_uri, test_case.expected_printed_url, test_case.is_valid);
  test_parse(test_case, URL_PARSE);
  test_parse(test_case, URL_PARSE_REGEX);
}

TEST_CASE("UrlParsePortStorage", "[proxy][parseurl]")
{
  // Validate the underlying URLImpl port storage rather than the printed form,
  // so the rejection path cannot leave the parsed text behind even when other
  // serialization paths only inspect m_ptr_port.
  struct Case {
    std::string input_uri;
    int         expected_port;    // numeric m_port value
    bool        expect_port_text; // true if m_ptr_port should be non-null
  };

  // clang-format off
  static const std::vector<Case> cases = {
    // In-range ports keep both the numeric value and the parsed text.
    {"https://www.example.com:8080/",   8080,  true },
    {"https://www.example.com:65535/",  65535, true },
    // Out-of-range ports clear both.
    {"https://www.example.com:65536/",  0,     false},
    {"https://www.example.com:99999/",  0,     false},
    {"https://www.example.com:131152/", 0,     false},
    // Ports that are not a number clear both.
    {"https://www.example.com:80abc/",  0,     false},
    {"https://www.example.com:abc/",    0,     false},
  };
  // clang-format on

  auto c = GENERATE(from_range(cases));
  CAPTURE(c.input_uri, c.expected_port, c.expect_port_text);

  URL      url;
  HdrHeap *heap = new_HdrHeap();
  url.create(heap);
  REQUIRE(url.parse(c.input_uri) == ParseResult::DONE);

  CHECK(url.m_url_impl->m_port == c.expected_port);
  if (c.expect_port_text) {
    CHECK(url.m_url_impl->m_ptr_port != nullptr);
    CHECK(url.m_url_impl->m_len_port > 0);
  } else {
    CHECK(url.m_url_impl->m_ptr_port == nullptr);
    CHECK(url.m_url_impl->m_len_port == 0);
  }

  heap->destroy();
}

TEST_CASE("UrlPrintLowerCaseSchemeHostHandlesHighBitBytes", "[proxy][urlprint]")
{
  constexpr auto HIGH_ORDER_BIT = static_cast<char>(0x80);

  std::string input_uri{"HTTP://High"};
  input_uri.push_back(HIGH_ORDER_BIT);
  input_uri.append(".Example/path");

  std::string expected_url{"http://high"};
  expected_url.push_back(HIGH_ORDER_BIT);
  expected_url.append(".example/path");

  URL      url;
  HdrHeap *heap = new_HdrHeap();
  url.create(heap);
  REQUIRE(url.parse_no_host_check(input_uri) == ParseResult::DONE);

  int   length      = 0;
  char *printed_url = url.string_get_ref(&length, URLNormalize::LC_SCHEME_HOST);
  REQUIRE(printed_url != nullptr);
  CHECK(std::string_view{printed_url, static_cast<std::string_view::size_type>(length)} == expected_url);

  heap->destroy();
}

struct get_hash_test_case {
  const std::string description;
  const std::string uri_1;
  const std::string uri_2;
  const bool        ignore_query;
  const bool        has_equal_hash;
};

constexpr bool HAS_EQUAL_HASH = true;
constexpr bool IGNORE_QUERY   = true;

// clang-format off
std::vector<get_hash_test_case> get_hash_test_cases = {
  {
    "No encoding: equal hashes",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Scheme encoded: equal hashes",
    "http%3C://one.example.com/a/path?name=value#some=value?with_question#fragment",
    "http<://one.example.com/a/path?name=value#some=value?with_question#fragment",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Host encoded: equal hashes",
    "http://one%2Eexample.com/a/path?name=value#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Path encoded: differing hashes",
    "http://one.example.com/a%2Fpath?name=value#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    !IGNORE_QUERY,
    !HAS_EQUAL_HASH,
  },
  {
    "Query = encoded: differing hashes",
    "http://one.example.com/a/path?name%3Dvalue#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    !IGNORE_QUERY,
    !HAS_EQUAL_HASH,
  },
  {
    "Query = encoded but ignore_query: equal hashes",
    "http://one.example.com/a/path?name%3Dvalue#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=value#some=value?with_question#fragment",
    IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Query internal encoded: differing hashes",
    "http://one.example.com/a/path?name=valu%5D#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=valu]#some=value?with_question#fragment",
    !IGNORE_QUERY,
    !HAS_EQUAL_HASH,
  },
  {
    "Query internal encoded but ignore_query: equal hashes",
    "http://one.example.com/a/path?name=valu%5D#some=value?with_question#fragment",
    "http://one.example.com/a/path?name=valu]#some=value?with_question#fragment",
    IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Fragment encoded: fragment is not part of the hash",
    "http://one.example.com/a/path?name=value#some=value?with_question#frag%7Dent",
    "http://one.example.com/a/path?name=value#some=value?with_question/frag}ent",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Username encoded: equal hashes",
    "mysql://my%7Eser:mypassword@localhost/mydatabase",
    "mysql://my~ser:mypassword@localhost/mydatabase",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Password encoded: equal hashes",
    "mysql://myuser:mypa%24sword@localhost/mydatabase",
    "mysql://myuser:mypa$sword@localhost/mydatabase",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Uppercase host: equal hashes",
    "http://ONE.EXAMPLE.COM/a/path?name=value",
    "http://one.example.com/a/path?name=value",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Mixed-case host: equal hashes",
    "http://One.Example.Com/a/path?name=value",
    "http://one.example.com/a/path?name=value",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    "Uppercase scheme: equal hashes",
    "HTTP://one.example.com/a/path?name=value",
    "http://one.example.com/a/path?name=value",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
  {
    // Long uppercase host crosses 16- and 32-byte SIMD body boundaries so
    // the wider paths (when compiled in) are exercised by this fixture.
    "Long uppercase host: equal hashes",
    "http://A-VERY-LONG-HOST-NAME-FOR-SIMD.EXAMPLE.COM/a/path",
    "http://a-very-long-host-name-for-simd.example.com/a/path",
    !IGNORE_QUERY,
    HAS_EQUAL_HASH,
  },
};

/** Return the hash related to a URI.
  *
  * @param[in] uri The URI to hash.
  * @return The hash of the URI.
 */
CryptoHash
get_hash(const std::string &uri, bool ignore_query)
{
  URL url;
  HdrHeap *heap = new_HdrHeap();
  url.create(heap);
  url.parse(uri);
  CryptoHash hash;
  url.hash_get(&hash, ignore_query);
  heap->destroy();
  return hash;
}

TEST_CASE("UrlHashGet", "[url][hash_get]")
{
  for (auto const &test_case : get_hash_test_cases) {
    std::string description = test_case.description + ": " + test_case.uri_1 + " vs " + test_case.uri_2;
    SECTION(description) {
      CryptoHash hash1 = get_hash(test_case.uri_1, test_case.ignore_query);
      CryptoHash hash2 = get_hash(test_case.uri_2, test_case.ignore_query);
      if (test_case.has_equal_hash) {
        CHECK(hash1 == hash2);
      } else {
        CHECK(hash1 != hash2);
      }
    }
  }
}

struct get_path_test_case {
  const std::string description;
  const std::string uri;
  const std::string path;
};

// clang-format off
std::vector<get_path_test_case> get_path_test_cases = {
  {
    "Semicolon in paths 1",
    "http://foo.test/abc/xyz;p1=1,p2=2",
    "abc/xyz;p1=1,p2=2",
  },
  {
    "Semicolon in paths 2",
    "http://foo.test/abc;p1=1,p2=2/xyz",
    "abc;p1=1,p2=2/xyz",
  },
  {
    "Semicolon in paths 3",
    "http://foo.test/abc/xyz;p1=1,p2=2?q1=1",
    "abc/xyz;p1=1,p2=2",
  },
  {
    "Semicolon in paths 4",
    "http://foo.test/abc;p1=1,p2=2/xyz?q1=1",
    "abc;p1=1,p2=2/xyz",
  },
};

/** Return the hash related to a URI.
  *
  * @param[in] uri The URI to hash.
  * @return The hash of the URI.
 */
TEST_CASE("UrlPathGet", "[url][path_get]")
{
  for (auto const &test_case : get_path_test_cases) {
    std::string description = test_case.description + ": " + test_case.uri + " -> " + test_case.path;
    SECTION(description) {
      URL url;
      HdrHeap *heap = new_HdrHeap();
      url.create(heap);
      url.parse(test_case.uri);
      auto path{url.path_get()};
      CHECK(path == test_case.path);
      heap->destroy();
    }
  }
}

// ATS 9.2 hashed "path" ";" "params" as separate cache-key components, always
// emitting the separator. The params component was removed from the parser, so
// ";params" now lives inside the path and the separator is already there. That
// makes the 9.2 key expressible through the current algorithm: it is the
// current key of the same URL with exactly one ";" between path and query.
namespace
{
/// A failing REQUIRE unwinds out of these helpers, so the heap is released by
/// scope exit rather than by a call that the unwind would skip.
struct HdrHeapDeleter {
  void
  operator()(HdrHeap *heap) const noexcept
  {
    heap->destroy();
  }
};

using HdrHeapPtr = std::unique_ptr<HdrHeap, HdrHeapDeleter>;

CryptoHash
hash92(char const *text)
{
  HdrHeapPtr heap{new_HdrHeap()};
  URL        url;

  url.create(heap.get());
  REQUIRE(url.parse(text, strlen(text)) == ParseResult::DONE);

  CryptoHash hash;

  url.hash_get92(&hash);

  return hash;
}

CryptoHash
hash_current(char const *text)
{
  HdrHeapPtr heap{new_HdrHeap()};
  URL        url;

  url.create(heap.get());
  REQUIRE(url.parse(text, strlen(text)) == ParseResult::DONE);

  CryptoHash hash;

  url.hash_get(&hash);

  return hash;
}

bool
has_params(char const *text)
{
  HdrHeapPtr heap{new_HdrHeap()};
  URL        url;

  url.create(heap.get());
  REQUIRE(url.parse(text, strlen(text)) == ParseResult::DONE);

  return url.has_path_params();
}
} // namespace

TEST_CASE("UrlHashGet92 reproduces the 9.2 cache key", "[url][hash_get92]")
{
  SECTION("a path without params gains the 9.2 separator")
  {
    CHECK(hash92("http://foo.test/path") == hash_current("http://foo.test/path;"));
    CHECK(hash92("http://foo.test/path?q=1") == hash_current("http://foo.test/path;?q=1"));
    // A ';' inside the query is not a params segment: 9.2 stopped the params
    // component at '?', so the path still gained a separator of its own.
    CHECK(hash92("http://foo.test/a?b;c") == hash_current("http://foo.test/a;?b;c"));
  }

  SECTION("a path carrying params already spells the 9.2 key")
  {
    CHECK(hash92("http://foo.test/a;b=1") == hash_current("http://foo.test/a;b=1"));
    CHECK(hash92("http://foo.test/a;b;c") == hash_current("http://foo.test/a;b;c"));
    CHECK(hash92("http://foo.test/a;b=1?q=1") == hash_current("http://foo.test/a;b=1?q=1"));
  }

  SECTION("the keys diverge only when the path has no params segment")
  {
    // This divergence is the whole reason the compatibility lookup exists.
    CHECK(hash92("http://foo.test/path") != hash_current("http://foo.test/path"));
    CHECK(hash92("http://foo.test/path?q=1") != hash_current("http://foo.test/path?q=1"));
    // ... and when it converges there is nothing for a second lookup to find.
    CHECK(hash92("http://foo.test/a;b=1") == hash_current("http://foo.test/a;b=1"));
  }

  SECTION("an escaped %3B is not a params segment")
  {
    // 9.2 split on the literal ';' only and hashed the path without unescaping,
    // so "%3B" stayed in the path and the separator was still appended. The
    // params check has to look at the raw path bytes, not the decoded ones.
    CHECK(hash92("http://foo.test/a%3Bb=1") == hash_current("http://foo.test/a%3Bb=1;"));
    CHECK(hash92("http://foo.test/a%3Bb=1?q=1") == hash_current("http://foo.test/a%3Bb=1;?q=1"));
    CHECK(hash92("http://foo.test/a%3bb=1") == hash_current("http://foo.test/a%3bb=1;"));
    // The escaped and literal forms were cached separately and must stay apart.
    CHECK(hash92("http://foo.test/a%3Bb=1") != hash92("http://foo.test/a;b=1"));
  }

  SECTION("has_path_params identifies the converging case")
  {
    CHECK(!has_params("http://foo.test/path"));
    CHECK(!has_params("http://foo.test/a?b;c"));
    CHECK(!has_params("http://foo.test/a%3Bb=1"));
    CHECK(has_params("http://foo.test/a;b=1"));
    CHECK(has_params("http://foo.test/a;b=1?q=1"));
  }
}

// URL getters must not construct std::string_view from a nullptr pointer
// (which is UB). Parts that are not present in the URL should return an
// empty string_view with data() == nullptr.
TEST_CASE("UrlMissingParts", "[url][missing_parts]")
{
  URL      url;
  HdrHeap *heap = new_HdrHeap();
  url.create(heap);

  // A freshly created URL with no parse has no components set.
  auto scheme{url.scheme_get()};
  auto user{url.user_get()};
  auto password{url.password_get()};
  auto host{url.host_get()};
  auto path{url.path_get()};
  auto query{url.query_get()};
  auto fragment{url.fragment_get()};

  CHECK(scheme.empty());
  CHECK(scheme.data() == nullptr);
  CHECK(user.empty());
  CHECK(user.data() == nullptr);
  CHECK(password.empty());
  CHECK(password.data() == nullptr);
  CHECK(host.empty());
  CHECK(host.data() == nullptr);
  CHECK(path.empty());
  CHECK(path.data() == nullptr);
  CHECK(query.empty());
  CHECK(query.data() == nullptr);
  CHECK(fragment.empty());
  CHECK(fragment.data() == nullptr);

  heap->destroy();
}

namespace
{
/// How a golden cache key is derived from its URL.
enum class KeyKind {
  CURRENT,
  CURRENT_IGNORE_QUERY,
  CURRENT_GENERATION,
  NINE_TWO,
  NINE_TWO_IGNORE_QUERY,
  HOST,
};

/** A cache key recorded from a released build.

    The cache on disk is addressed by these values, so a change to any of them makes every object cached by an
    earlier build unreachable after an upgrade.
 */
struct golden_key_case {
  char const *uri; ///< The URL, or LONG_URI for the one built by long_uri().
  KeyKind     kind;
  char const *md5;    ///< Expected key, as hex, when the cache keys with MD5.
  char const *sha256; ///< Expected key, as hex, when the cache keys with SHA-256 (FIPS builds).
};

constexpr cache_generation_t GOLDEN_GENERATION = 7;
constexpr std::string_view   LONG_URI          = "LONG";

std::string
long_uri()
{
  // Longer than the hashing scratch buffer, so the key is fed to the hash in several pieces.
  return "http://www.example.com/" + std::string(9000, 'a') + "?q=" + std::string(500, 'b');
}

std::string
golden_key_hex(std::string const &uri, KeyKind kind)
{
  HdrHeapPtr heap{new_HdrHeap()};
  URL        url;

  url.create(heap.get());
  REQUIRE(url.parse(uri.data(), uri.size()) == ParseResult::DONE);

  CryptoHash hash;
  switch (kind) {
  case KeyKind::CURRENT:
    url.hash_get(&hash);
    break;
  case KeyKind::CURRENT_IGNORE_QUERY:
    url.hash_get(&hash, true);
    break;
  case KeyKind::CURRENT_GENERATION:
    url.hash_get(&hash, false, GOLDEN_GENERATION);
    break;
  case KeyKind::NINE_TWO:
    url.hash_get92(&hash);
    break;
  case KeyKind::NINE_TWO_IGNORE_QUERY:
    url.hash_get92(&hash, true);
    break;
  case KeyKind::HOST:
    url.host_hash_get(&hash);
    break;
  }

  char hex[CRYPTO_HEX_SIZE];
  return hash.toHexStr(hex);
}

// clang-format off
std::vector<golden_key_case> const golden_key_cases = {
  {"http://www.example.com/", KeyKind::CURRENT,
   "5AF504A1B31E8A29EBB0295B760553EC",
   "AB2EDC15BECD0B26227A68C93806A2B4EE53CBEC3FC9CB9C511EAC7ED7599264"},
  {"http://www.example.com/", KeyKind::CURRENT_IGNORE_QUERY,
   "5AF504A1B31E8A29EBB0295B760553EC",
   "AB2EDC15BECD0B26227A68C93806A2B4EE53CBEC3FC9CB9C511EAC7ED7599264"},
  {"http://www.example.com/", KeyKind::CURRENT_GENERATION,
   "36636698F3D1BC7EE7E84662F72EF19B",
   "7CEE04EF2167C3CD9E56712937829C96EF1B2EAE8ACAF8F54A092F9F380EA002"},
  {"http://www.example.com/", KeyKind::NINE_TWO,
   "642AE4C8CE41D9D4C3F02B6A6F7EB5B6",
   "52CA739BD91E8002E4411F3D75D27931B82F57A7B72D1CBB0F68E0CCC2A423FE"},
  {"http://www.example.com/", KeyKind::NINE_TWO_IGNORE_QUERY,
   "642AE4C8CE41D9D4C3F02B6A6F7EB5B6",
   "52CA739BD91E8002E4411F3D75D27931B82F57A7B72D1CBB0F68E0CCC2A423FE"},
  {"http://www.example.com/", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::CURRENT,
   "EBE6B316AA4FCD2421B581FE25ECD84E",
   "60E9521218344B23EDE770FEBDFC78DB46B784C6C2E8D7E6AEF61A5F83310E20"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::CURRENT_IGNORE_QUERY,
   "EBE6B316AA4FCD2421B581FE25ECD84E",
   "60E9521218344B23EDE770FEBDFC78DB46B784C6C2E8D7E6AEF61A5F83310E20"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::CURRENT_GENERATION,
   "37C49CDC5DD9F306BF77F70E2F1C1B4A",
   "CF4424D15352A19BDA7FB263D2C749C6EF841218EE404ABE61551AF2F5431AA5"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::NINE_TWO,
   "BE32213B3D71F09D1C86F4FCCCCB41B1",
   "7DD233FF14C0FB29F066757F1297D8CFC0313799C6731670C010E5FFA58BF285"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::NINE_TWO_IGNORE_QUERY,
   "BE32213B3D71F09D1C86F4FCCCCB41B1",
   "7DD233FF14C0FB29F066757F1297D8CFC0313799C6731670C010E5FFA58BF285"},
  {"http://www.example.com/path/to/object.jpg", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::CURRENT,
   "4A906591112F12F2C22822D592B2CAA2",
   "938BD0D02523C3CC5BB6A48236FE0E8297BCA26F3948884DD41D98E28D741C53"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::CURRENT_IGNORE_QUERY,
   "625A463EEAD097257FBD2C16002301B6",
   "39ADC7052367B823F4F722996D5AAFEDB81B0D4D6D3B85B92D0B6E1B7E68CC23"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::CURRENT_GENERATION,
   "2A3FE882D1728A105D41A752E037D80C",
   "8257C7BCACEFA03F4B86D56AFF2A4AA9C7139537D8CBF2FFFDC048436CF1F81A"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::NINE_TWO,
   "63530EE17B653F20D7C34CE1DD94FFE8",
   "DEE9E083C62D1444C9E0E707590434D9CC769CCE7E772CEE19F9F0259D2BD572"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::NINE_TWO_IGNORE_QUERY,
   "FCD85800969439B1EB151676A0D972C0",
   "D7F06226B93580DBEE3CD59819A1ECBBB5A86ED39F5FF122F67216D6AD4A3997"},
  {"http://www.example.com:8080/path/to/object.jpg?a=1&b=2", KeyKind::HOST,
   "F712668B690A1EBEAABE4A61226E2FEA",
   "4AF176BBEA99525EF31642794AF4C864999CF875B33DABAE063989D6A28AA937"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::CURRENT,
   "0CBD4072B23AB174204B00C6FC323B73",
   "6B6DB7295CFB2AFF43CF28D6562198B8D3F00FC9F600BE39EE6021D565EC230A"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::CURRENT_IGNORE_QUERY,
   "2229638D6F009AFF9E27A0D6CC009A9E",
   "3576FD889EE8548DDD3C61869F70925C400D6F20E1C4D4824FBA734D0FD802DC"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::CURRENT_GENERATION,
   "04E0F8E1C5069289E3E9426DC41F166D",
   "53BC891C1D786615F884E1C57085317576C18B3AC1D04040615AE2612D1159D6"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::NINE_TWO,
   "79D8C9A03D3B7620B3A42E815FF1E5E4",
   "9093F3C488AB607828AB70DDA636C6C9B51C0125E52B549B91E7B403AF748AF4"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::NINE_TWO_IGNORE_QUERY,
   "34975FF72E24E372D94A03DDE124CE8F",
   "55FB63CD48D32DAB0B626DC122553BC10A601FE6000A075A85C45E63C9B5520D"},
  {"https://www.example.com/path/to/object.jpg?a=1", KeyKind::HOST,
   "1CE0B45D2E7D2181CC6A96D111790834",
   "953B71F88B0DDA7AD9847FAC9784F16D95D0540CA3C2A353359A625B895480B9"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::CURRENT,
   "ECB3A4C837BDF047832F6502F45886C2",
   "86C8FCE10A00F65A136BFAE28BD5686D91CEF9FF1F9B4FA6D76CEBDD443425A7"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::CURRENT_IGNORE_QUERY,
   "ECB3A4C837BDF047832F6502F45886C2",
   "86C8FCE10A00F65A136BFAE28BD5686D91CEF9FF1F9B4FA6D76CEBDD443425A7"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::CURRENT_GENERATION,
   "EECA54D38705DA4873FCDC88F49FA521",
   "6BCC81BB22A9548F92631F45AB8CE555EBC6A757A2A9555913F9630C653A9A20"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::NINE_TWO,
   "910D59B5BC9D97C1E10B6032D023114B",
   "54A73D1918C314020180020FC646CCB8D79BE13640EC923CFC8AA74044E3DA39"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::NINE_TWO_IGNORE_QUERY,
   "910D59B5BC9D97C1E10B6032D023114B",
   "54A73D1918C314020180020FC646CCB8D79BE13640EC923CFC8AA74044E3DA39"},
  {"http://WWW.Example.COM/Mixed/Case", KeyKind::HOST,
   "6BED0F7E9E3188088AD320C70770362A",
   "A59B88F9CF5FDD4B51D4F6CC607ECA01AE7F792434750547D95030F71F70FE81"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::CURRENT,
   "61373653B2B298962B6B2EC5DB43D8FA",
   "6361CFD24FF22D0BC8E9E500BAFDFA2AFFC0860CB4DA6CA45CA45DC326D8E869"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::CURRENT_IGNORE_QUERY,
   "33CB2103E269759308C3FFC82F741C2D",
   "0CD64576FD90D1471F34845DFB27F7ED54DFB182C435ECE571C4CA4F5CB2DC31"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::CURRENT_GENERATION,
   "CB2961187DD2220DC192CD99AA64E177",
   "1E5BC7A0B6DD1BA7F02006D2A2D96D8EAC3687CE34E8CE5F0C7C84A3B6A15C00"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::NINE_TWO,
   "61373653B2B298962B6B2EC5DB43D8FA",
   "6361CFD24FF22D0BC8E9E500BAFDFA2AFFC0860CB4DA6CA45CA45DC326D8E869"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::NINE_TWO_IGNORE_QUERY,
   "33CB2103E269759308C3FFC82F741C2D",
   "0CD64576FD90D1471F34845DFB27F7ED54DFB182C435ECE571C4CA4F5CB2DC31"},
  {"http://user:secret@www.example.com/p;type=a?q=1#frag", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::CURRENT,
   "D0AE68713DD3ECAEDD53A135A7319733",
   "E4B8D446CBA1189725A5290D69FE95C7EC3B71796E6A433B734B82C1E3A576C7"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::CURRENT_IGNORE_QUERY,
   "D0AE68713DD3ECAEDD53A135A7319733",
   "E4B8D446CBA1189725A5290D69FE95C7EC3B71796E6A433B734B82C1E3A576C7"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::CURRENT_GENERATION,
   "F804C1B9D80420D70F1B04649F5DDB58",
   "46AF63DCF1318FB134294446F25DCA76A58B1E03726D47A559B81B6B45BD849E"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::NINE_TWO,
   "40E67A8ACF94823782C0E83C82560B61",
   "B10EFDC092D16E177AA8858A569E870A194D84D82AB6FC5DED6B5A30422BDC5D"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::NINE_TWO_IGNORE_QUERY,
   "40E67A8ACF94823782C0E83C82560B61",
   "B10EFDC092D16E177AA8858A569E870A194D84D82AB6FC5DED6B5A30422BDC5D"},
  {"http://www.example.com/a%20b/%7Euser/%2Fslash", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::CURRENT,
   "AA4BD64709C667C338D8C546D1E39DE7",
   "3E3E70740BC9B0EF6A984FB68CFF65C2AFE2249CA9E95D937B8444138618E95D"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::CURRENT_IGNORE_QUERY,
   "AEFBFC718C2568572D85A254B3D451B6",
   "3B2163C887A6AF84C34327A50D664197FFC55DB0973D0988B3203365356F6424"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::CURRENT_GENERATION,
   "A9D8E8B4E82F5B3131257DEB0BE005AC",
   "506652E37B3B58F3DAC16E5D7E57D0B300A5811E9388A9C05E49B31605486367"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::NINE_TWO,
   "AA4BD64709C667C338D8C546D1E39DE7",
   "3E3E70740BC9B0EF6A984FB68CFF65C2AFE2249CA9E95D937B8444138618E95D"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::NINE_TWO_IGNORE_QUERY,
   "AEFBFC718C2568572D85A254B3D451B6",
   "3B2163C887A6AF84C34327A50D664197FFC55DB0973D0988B3203365356F6424"},
  {"http://www.example.com/a;b=1?q=1", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::CURRENT,
   "3F2954F5EE52494A0497D344EB687881",
   "10F7AEE058E2ABEEB854AEB279EA6CFC22042BE99D2667ECEE03B674CE05FD29"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::CURRENT_IGNORE_QUERY,
   "3F2954F5EE52494A0497D344EB687881",
   "10F7AEE058E2ABEEB854AEB279EA6CFC22042BE99D2667ECEE03B674CE05FD29"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::CURRENT_GENERATION,
   "7E858E24A93F72373952A0AFD68EB2C7",
   "C502E45A0B009AB41888C7E300ACAE304789605F871664AD4B857BB2AE55B39F"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::NINE_TWO,
   "E3DAD71E9E2A75C3F62E882CF592D056",
   "371757FA87485FDF8BDB664F1EBB0A1B0DAD7F051D297BD06597DDC0A39E8C16"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::NINE_TWO_IGNORE_QUERY,
   "E3DAD71E9E2A75C3F62E882CF592D056",
   "371757FA87485FDF8BDB664F1EBB0A1B0DAD7F051D297BD06597DDC0A39E8C16"},
  {"http://[2001:db8::1]:8443/v6/path", KeyKind::HOST,
   "59F3CACD6CA6E74472D2BDAFA3EE883B",
   "DC726A5DA31204BF660F07A01E8E1124B397E2E2A33FECD3C9FCF8174B9471F0"},
  {"LONG", KeyKind::CURRENT,
   "B47C65559582749DA123FFB3E1698BD5",
   "784337C7E0C42F6BAFB8E4C1A15F723DE5DCDA79F649EB4AD7F9131B36F38171"},
  {"LONG", KeyKind::CURRENT_IGNORE_QUERY,
   "DF1400762964359CEB111CA3814A1477",
   "343051DCC8B224A92CD9D1C636415C68F6F3536B6CDDB3D2605695D52BF3CE2C"},
  {"LONG", KeyKind::CURRENT_GENERATION,
   "EF0C6038D2CB975846519F8CA47970BF",
   "219487617FA718F9E608C3F71A32B2B3E8DA1E66C661C28121ED05F30C04A360"},
  {"LONG", KeyKind::NINE_TWO,
   "E10DB2F2A63EF50FA255948D4C6C5216",
   "8E6FB57CE6F6B8BDE39228C64C221DE3E6131CF521C26B321E4F2B09CFDA6127"},
  {"LONG", KeyKind::NINE_TWO_IGNORE_QUERY,
   "A74A13EFC54731902CB3F308F7B4B7C3",
   "7B7551E893C15BD35AF5E15602A36DEAE29DC8E42A295100D56A04878E818514"},
  {"LONG", KeyKind::HOST,
   "EB52C217797F57E77167BC3AF1F138DB",
   "BF112F56AD1E69ABCA65215957812E300BD530C8C3E652365D8AD85C0266620D"},
};
// clang-format on
} // namespace

TEST_CASE("UrlHashGet matches cache keys of earlier builds", "[url][hash_get][golden]")
{
  for (auto const &test_case : golden_key_cases) {
    std::string const uri = test_case.uri == LONG_URI ? long_uri() : std::string{test_case.uri};
#if TS_ENABLE_FIPS == 1
    std::string_view const expected = test_case.sha256;
#else
    std::string_view const expected = test_case.md5;
#endif
    INFO("uri: " << test_case.uri << " kind: " << static_cast<int>(test_case.kind));
    CHECK(golden_key_hex(uri, test_case.kind) == expected);
  }
}
