/** @file

  Unit tests for the check that a DNS response belongs to a query.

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

#include "../P_DNSQuestion.h"

#include "tscore/ink_resolver.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <string>
#include <string_view>

namespace
{
constexpr bool MATCHES = true;  ///< The response belongs to the query.
constexpr bool DIFFERS = false; ///< The response does not belong to the query.

constexpr int QUERY_FLAGS    = 0x0100; ///< Recursion desired.
constexpr int RESPONSE_FLAGS = 0x8180; ///< Response, recursion desired and available.

std::string
uint16(int value)
{
  return {static_cast<char>(value >> 8), static_cast<char>(value)};
}

/// A DNS header with the number of questions in @a qdcount.
std::string
header(int flags, int qdcount)
{
  return uint16(0x1234) + uint16(flags) + uint16(qdcount) + uint16(0) + uint16(0) + uint16(0);
}

/// The question for @a name, which must not end with a dot.
std::string
question(std::string_view name, int type = T_A, int dns_class = C_IN)
{
  std::string result;
  for (size_t end = 0; end != std::string_view::npos;) {
    end                          = name.find('.');
    std::string_view const label = name.substr(0, end);
    result.append(1, static_cast<char>(label.size())).append(label);
    name.remove_prefix(end == std::string_view::npos ? name.size() : end + 1);
  }
  return result.append(1, '\0') + uint16(type) + uint16(dns_class);
}

bool
matches(std::string const &response, std::string const &query)
{
  return dns_question_matches(reinterpret_cast<unsigned char const *>(response.data()), static_cast<int>(response.size()),
                              reinterpret_cast<unsigned char const *>(query.data()), static_cast<int>(query.size()));
}

struct ResponseCase {
  char const *description; ///< What the case exercises.
  std::string response;    ///< The response to a query for the address of www.example.com.
  bool        expected;    ///< Whether the response belongs to the query.
};
} // namespace

TEST_CASE("DNS responses must have the question of the query", "[dns][question]")
{
  std::string const query = header(QUERY_FLAGS, 1) + question("www.example.com");
  std::string const ok    = header(RESPONSE_FLAGS, 1);
  std::string const same  = ok + question("www.example.com");

  auto const test = GENERATE_COPY(values<ResponseCase>({
    {"same question", same, MATCHES},
    {"answer after the question", same + "answer", MATCHES},
    {"upper case characters", ok + question("WwW.eXample.COM"), MATCHES},
    {"error with the question", header(RESPONSE_FLAGS | NXDOMAIN, 1) + question("www.example.com"), MATCHES},
    {"error without a question", header(RESPONSE_FLAGS | FORMERR, 0), MATCHES},
    {"no error and no question", header(RESPONSE_FLAGS, 0) + "answer", DIFFERS},
    {"NXDOMAIN without a question", header(RESPONSE_FLAGS | NXDOMAIN, 0), DIFFERS},
    {"other name", ok + question("www.examp1e.com"), DIFFERS},
    {"longer name", ok + question("www.example.com.au"), DIFFERS},
    {"shorter name", ok + question("www.example") + "answer", DIFFERS},
    {"other type", ok + question("www.example.com", T_AAAA), DIFFERS},
    {"other class", ok + question("www.example.com", T_A, C_CHAOS), DIFFERS},
    {"two questions", header(RESPONSE_FLAGS, 2) + question("www.example.com"), DIFFERS},
    {"query", query, DIFFERS},
    {"cut question", same.substr(0, same.size() - 1), DIFFERS},
    {"cut header", same.substr(0, HFIXEDSZ - 1), DIFFERS},
    {"empty packet", "", DIFFERS},
  }));
  CAPTURE(test.description);

  CHECK(matches(test.response, query) == test.expected);
}
