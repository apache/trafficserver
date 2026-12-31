/** @file

  Unit tests for HttpTransactCache.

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

#include "main.h"

#include "iocore/cache/HttpTransactCache.h"
#include "proxy/hdrs/HTTP.h"

#include <catch2/generators/catch_generators.hpp>

#include <string>

int  cache_vols           = 1;
bool reuse_existing_cache = false;

namespace
{

constexpr ink_time_t RESPONSE_RECEIVED_TIME = 1736208000; ///< Tue, 07 Jan 2025 00:00:00 GMT

/** Owns a parsed header for the duration of a test case. */
class ParsedHeader
{
public:
  ParsedHeader(HTTPType type, std::string const &text)
  {
    HTTPParser  parser;
    char const *start = text.data();
    char const *end   = start + text.size();

    http_parser_init(&parser);
    _hdr.create(type);
    auto const result =
      type == HTTPType::REQUEST ? _hdr.parse_req(&parser, &start, end, true) : _hdr.parse_resp(&parser, &start, end, true);
    http_parser_clear(&parser);
    REQUIRE(result == ParseResult::DONE);
  }

  ~ParsedHeader() { _hdr.destroy(); }

  ParsedHeader(ParsedHeader const &)            = delete;
  ParsedHeader &operator=(ParsedHeader const &) = delete;

  HTTPHdr *
  get()
  {
    return &_hdr;
  }

private:
  HTTPHdr _hdr;
};

struct ConditionalCase {
  char const *description;     ///< What the case exercises.
  char const *request_fields;  ///< The client's conditional fields.
  char const *status_line;     ///< Status code and reason of the selected response.
  char const *response_fields; ///< The validators of the selected response.
  HTTPStatus  expected;        ///< The status the client should be answered with.
};

#define LM_OLDER "Sun, 05 Jan 2025 00:00:00 GMT"
#define LM       "Mon, 06 Jan 2025 00:00:00 GMT"
#define LM_NEWER "Tue, 07 Jan 2025 00:00:00 GMT"

constexpr char const *OK         = "200 OK";
constexpr char const *VALIDATORS = "ETag: \"s1\"\r\nLast-Modified: " LM "\r\n";
constexpr char const *ETAG_ONLY  = "ETag: \"s1\"\r\n";
constexpr char const *NONE       = "";

} // end anonymous namespace

TEST_CASE("Client conditionals select the response status", "[cache][http]")
{
  auto const test = GENERATE(values<ConditionalCase>({
    {"no conditionals",                                    NONE,                                                             OK,                        VALIDATORS,           HTTPStatus::OK                 },

    {"If-Match matches",                                   "If-Match: \"s1\"\r\n",                                           OK,                        VALIDATORS,           HTTPStatus::OK                 },
    {"If-Match list matches",                              "If-Match: \"x\", \"s1\"\r\n",                                    OK,                        VALIDATORS,           HTTPStatus::OK                 },
    {"If-Match does not match",                            "If-Match: \"x\"\r\n",                                            OK,                        VALIDATORS,           HTTPStatus::PRECONDITION_FAILED},
    {"If-Match never matches weakly",                      "If-Match: W/\"s1\"\r\n",                                         OK,                        "ETag: W/\"s1\"\r\n", HTTPStatus::PRECONDITION_FAILED},
    {"If-Match star without an ETag",                      "If-Match: *\r\n",                                                OK,                        NONE,                 HTTPStatus::OK                 },

    {"If-Unmodified-Since passes",                         "If-Unmodified-Since: " LM "\r\n",                                OK,                        VALIDATORS,           HTTPStatus::OK                 },
    {"If-Unmodified-Since fails",                          "If-Unmodified-Since: " LM_OLDER "\r\n",                          OK,                        VALIDATORS,           HTTPStatus::PRECONDITION_FAILED},
    {"If-Unmodified-Since without Last-Modified",          "If-Unmodified-Since: " LM_OLDER "\r\n",                          OK,                        ETAG_ONLY,            HTTPStatus::OK                 },
    {"If-Unmodified-Since with an invalid date",           "If-Unmodified-Since: garbage\r\n",                               OK,                        VALIDATORS,           HTTPStatus::OK                 },
    {"invalid If-Unmodified-Since leaves If-None-Match",   "If-Unmodified-Since: garbage\r\nIf-None-Match: \"s1\"\r\n",      OK,
     VALIDATORS,                                                                                                                                                              HTTPStatus::NOT_MODIFIED       },

    {"passing If-Match hides If-Unmodified-Since",         "If-Match: \"s1\"\r\nIf-Unmodified-Since: " LM_OLDER "\r\n",      OK,                        VALIDATORS,
     HTTPStatus::OK                                                                                                                                                                                          },
    {"failing If-Match hides If-Unmodified-Since",         "If-Match: \"x\"\r\nIf-Unmodified-Since: " LM_NEWER "\r\n",       OK,                        VALIDATORS,
     HTTPStatus::PRECONDITION_FAILED                                                                                                                                                                         },

    {"If-Match fails before If-None-Match matches",        "If-Match: \"x\"\r\nIf-None-Match: \"s1\"\r\n",                   OK,                        VALIDATORS,
     HTTPStatus::PRECONDITION_FAILED                                                                                                                                                                         },
    {"If-Match fails before If-None-Match misses",         "If-Match: \"x\"\r\nIf-None-Match: \"y\"\r\n",                    OK,                        VALIDATORS,
     HTTPStatus::PRECONDITION_FAILED                                                                                                                                                                         },
    {"If-Match fails before If-Modified-Since",            "If-Match: \"x\"\r\nIf-Modified-Since: " LM "\r\n",               OK,                        VALIDATORS,
     HTTPStatus::PRECONDITION_FAILED                                                                                                                                                                         },
    {"If-Match passes, then If-None-Match matches",        "If-Match: \"s1\"\r\nIf-None-Match: \"s1\"\r\n",                  OK,                        VALIDATORS,
     HTTPStatus::NOT_MODIFIED                                                                                                                                                                                },
    {"If-Match passes, then If-None-Match misses",         "If-Match: \"s1\"\r\nIf-None-Match: \"y\"\r\n",                   OK,                        VALIDATORS,           HTTPStatus::OK                 },
    {"If-Unmodified-Since fails before If-None-Match",     "If-Unmodified-Since: " LM_OLDER "\r\nIf-None-Match: \"s1\"\r\n", OK,
     VALIDATORS,                                                                                                                                                              HTTPStatus::PRECONDITION_FAILED},
    {"If-Unmodified-Since passes, then If-Modified-Since", "If-Unmodified-Since: " LM "\r\nIf-Modified-Since: " LM "\r\n",   OK,
     VALIDATORS,                                                                                                                                                              HTTPStatus::NOT_MODIFIED       },

    {"If-None-Match matches",                              "If-None-Match: \"s1\"\r\n",                                      OK,                        VALIDATORS,           HTTPStatus::NOT_MODIFIED       },
    {"If-None-Match hides If-Modified-Since",              "If-None-Match: \"y\"\r\nIf-Modified-Since: " LM "\r\n",          OK,                        VALIDATORS,
     HTTPStatus::OK                                                                                                                                                                                          },
    {"If-Modified-Since not modified",                     "If-Modified-Since: " LM "\r\n",                                  OK,                        VALIDATORS,           HTTPStatus::NOT_MODIFIED       },
    {"If-Modified-Since modified",                         "If-Modified-Since: " LM_OLDER "\r\n",                            OK,                        VALIDATORS,           HTTPStatus::OK                 },

    {"404 ignores If-Match",                               "If-Match: \"x\"\r\n",                                            "404 Not Found",           VALIDATORS,           HTTPStatus::NOT_FOUND          },
    {"404 ignores If-Unmodified-Since",                    "If-Unmodified-Since: " LM_OLDER "\r\n",                          "404 Not Found",           VALIDATORS,
     HTTPStatus::NOT_FOUND                                                                                                                                                                                   },
    {"404 ignores If-None-Match",                          "If-None-Match: \"s1\"\r\n",                                      "404 Not Found",           VALIDATORS,           HTTPStatus::NOT_FOUND          },
    {"404 ignores If-Modified-Since",                      "If-Modified-Since: " LM "\r\n",                                  "404 Not Found",           VALIDATORS,           HTTPStatus::NOT_FOUND          },
    {"301 ignores If-None-Match",                          "If-None-Match: \"s1\"\r\n",                                      "301 Moved Permanently",   VALIDATORS,           HTTPStatus::MOVED_PERMANENTLY  },
    {"stored 412 stays a 412",                             "If-Match: \"s1\"\r\n",                                           "412 Precondition Failed", VALIDATORS,           HTTPStatus::PRECONDITION_FAILED},
  }));
  CAPTURE(test.description, test.request_fields, test.status_line, test.response_fields);

  ParsedHeader request{HTTPType::REQUEST,
                       std::string{"GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n"} + test.request_fields + "\r\n"};
  ParsedHeader response{HTTPType::RESPONSE, std::string{"HTTP/1.1 "} + test.status_line + "\r\n" + test.response_fields + "\r\n"};

  CHECK(HttpTransactCache::match_response_to_request_conditionals(request.get(), response.get(), RESPONSE_RECEIVED_TIME) ==
        test.expected);
}
