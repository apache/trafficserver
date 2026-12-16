/** @file

   Catch-based tests for the method ACL matching rules in MethodMatch.h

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

#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "proxy/hdrs/MethodMatch.h"

namespace
{
// Expected outcomes for a request method checked against an allow rule and a deny rule that both
// list GET and FETCH.
constexpr bool ALLOW_MATCHES = true;  ///< The allow rule admits the request method.
constexpr bool ALLOW_MISSES  = false; ///< The allow rule does not admit the request method.
constexpr bool DENY_MATCHES  = true;  ///< The deny rule catches the request method.
constexpr bool DENY_MISSES   = false; ///< The deny rule does not catch the request method.

/// Expected well known method for a configured name that is not a well known method.
constexpr char const *NONSTANDARD = nullptr;

/// One request method and how each kind of rule for GET and FETCH should treat it.
struct RequestMethodCase {
  char const *description;    ///< What the case exercises.
  char const *method;         ///< The request method as the client spelled it.
  bool        is_allow_match; ///< Whether the allow rule matches @c method.
  bool        is_deny_match;  ///< Whether the deny rule matches @c method.
};

/// One configured method name and the well known method it should name.
struct ConfigMethodCase {
  char const *description; ///< What the case exercises.
  char const *name;        ///< The method name as written in the configuration.
  char const *wks_method;  ///< The exact spelling of the well known method @c name names, or @c NONSTANDARD.
};

/** Whether a rule listing the well known method GET and the nonstandard method FETCH matches
 * @a method, decided the way both method ACLs decide it.
 *
 * @param[in] method The request method as the client spelled it.
 * @param[in] how How the rule compares methods.
 * @return Whether the rule matches @a method.
 */
bool
rule_matches(std::string_view method, MethodCase how)
{
  // The parser's case sensitive index, as http_parser_parse_req sets it.
  int const wksidx = hdrtoken_method_tokenize(method.data(), method.size());

  if (int const idx = acl_method_index(wksidx, method, how); idx >= 0) {
    return idx == HTTP_WKSIDX_GET - HTTP_WKSIDX_CONNECT;
  }
  return acl_method_name_matches("FETCH", method, how);
}
} // namespace

TEST_CASE("Method ACL rules deny case variants but allow only exact spellings", "[MethodMatch]")
{
  auto const test = GENERATE(values<RequestMethodCase>({
    {"well known method, listed spelling",     "GET",    ALLOW_MATCHES, DENY_MATCHES},
    {"well known method, lowercase",           "get",    ALLOW_MISSES,  DENY_MATCHES},
    {"well known method, mixed case",          "Get",    ALLOW_MISSES,  DENY_MATCHES},
    {"nonstandard method, listed spelling",    "FETCH",  ALLOW_MATCHES, DENY_MATCHES},
    {"nonstandard method, lowercase",          "fetch",  ALLOW_MISSES,  DENY_MATCHES},
    {"nonstandard method, mixed case",         "FeTcH",  ALLOW_MISSES,  DENY_MATCHES},
    {"unlisted well known method",             "POST",   ALLOW_MISSES,  DENY_MISSES },
    {"unlisted well known method, lowercase",  "post",   ALLOW_MISSES,  DENY_MISSES },
    {"unlisted nonstandard method",            "PATCHY", ALLOW_MISSES,  DENY_MISSES },
    {"well known token that is not a method",  "Date",   ALLOW_MISSES,  DENY_MISSES },
    {"non-method well known token, lowercase", "date",   ALLOW_MISSES,  DENY_MISSES },
  }));
  CAPTURE(test.description, test.method);

  CHECK(rule_matches(test.method, MethodCase::EXACT) == test.is_allow_match);
  CHECK(rule_matches(test.method, MethodCase::FOLD) == test.is_deny_match);
}

TEST_CASE("Configured method names fold case for well known methods only", "[MethodMatch]")
{
  auto const test = GENERATE(values<ConfigMethodCase>({
    {"well known method",                     "GET",    "GET"      },
    {"well known method, lowercase",          "get",    "GET"      },
    {"another well known method, lowercase",  "delete", "DELETE"   },
    {"nonstandard method",                    "FETCH",  NONSTANDARD},
    {"well known token that is not a method", "Date",   NONSTANDARD},
  }));
  CAPTURE(test.description, test.name);

  int const expected = test.wks_method == NONSTANDARD ?
                         -1 :
                         hdrtoken_method_tokenize(test.wks_method, std::string_view{test.wks_method}.size()) - HTTP_WKSIDX_CONNECT;
  CHECK(acl_config_method_index(test.name) == expected);
}
