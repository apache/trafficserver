/** @file

  Rxp matching with and without the PCRE2 JIT.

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

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "txn_box/Rxp_code.h"

namespace
{
struct MatchDeleter {
  void
  operator()(pcre2_match_data *md)
  {
    pcre2_match_data_free(md);
  }
};
using MatchData = std::unique_ptr<pcre2_match_data, MatchDeleter>;

/// Reach the compiled code to ask PCRE2 whether the JIT compile took.
struct RxpProbe : Rxp {
  static bool
  jit_compiled(Rxp const &rxp)
  {
    size_t size = 0;
    return pcre2_pattern_info((rxp.*(&RxpProbe::_rxp)).get(), PCRE2_INFO_JITSIZE, &size) == 0 && size > 0;
  }
};

/// PCRE2 before 10.30 can recurse on the thread stack in the interpreter. Rxp then does not
/// retry a match that exhausted the JIT stack.
bool
interpreter_uses_heap()
{
  uint32_t stack_p = 1;
  return pcre2_config(PCRE2_CONFIG_STACKRECURSE, &stack_p) >= 0 && stack_p == 0;
}

/// Whether PCRE2 can JIT compile @a pattern on this host. PCRE2_CONFIG_JIT reports only build time
/// support. pcre2_jit_compile also fails when the host denies executable memory or the pattern has
/// an item the JIT does not support, and Rxp then uses the interpreter.
bool
jit_compiles(std::string_view pattern, bool nc)
{
  int         errc    = 0;
  PCRE2_SIZE  err_off = 0;
  pcre2_code *code =
    pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(), nc ? PCRE2_CASELESS : 0, &errc, &err_off, nullptr);
  REQUIRE(code != nullptr);
  int const rc = pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);
  pcre2_code_free(code);
  return rc == 0;
}

Rxp
parse(std::string_view pattern, bool nc, bool jit_p)
{
  Rxp::Options opt{};
  opt.f.nc             = nc;
  auto &&[rxp, errata] = Rxp::parse(swoc::TextView{pattern}, opt, jit_p);
  REQUIRE(errata.is_ok());
  return std::move(rxp);
}

MatchData
match_data(Rxp const &rxp)
{
  return MatchData{pcre2_match_data_create(rxp.capture_count(), nullptr)};
}

std::vector<PCRE2_SIZE>
groups(pcre2_match_data *md, int rc)
{
  auto *ov = pcre2_get_ovector_pointer(md);
  return {ov, ov + 2 * (rc > 0 ? rc : 0)};
}

struct Case {
  std::string_view pattern;
  bool             nc;
  std::string_view subject;
};

// Expressions from the txn_box tests and documentation, with matching and non-matching subjects.
Case const CASES[] = {
  {R"(^v1/video/channels/(.*)/subchannel/(.*))",                                                                  false, "v1/video/channels/delain/subchannel/streaming"},
  {R"(^v1/video/channels/(.*)/subchannel/(.*))",                                                                  false, "v1/video/channels/delain"                     },
  {R"(^(?:(.*?)[.])?mail(?:[.](.*?))?$)",                                                                         false, "us.mail.example"                              },
  {R"(^(?:(.*?)[.])?mail(?:[.](.*?))?$)",                                                                         false, "mailbox"                                      },
  {R"(^rxp/([^-]+)-key(?:/(.*))?)",                                                                               false, "rxp/alpha-key/beta/gamma"                     },
  {R"(^channel=(?:(?:.* metal)|(?:.*symphonic.*)))",                                                              false, "channel=dutch symphonic metal"                },
  {R"(^https?://([^/]+)/)",                                                                                       true,  "HTTPS://Delain.Example/music"                 },
  {R"((.*?)[&;]emailaddress=[^&;]*(.*)$)",                                                                        true,  "a=1&EmailAddress=x@y.z&b=2"                   },
  {R"(^(.*)%26emailAddress%3D.*?(%26.*)?$)",                                                                      true,  "q%3D1%26EMAILADDRESS%3Dx%40y%26r%3D2"         },
  {R"(domain=(?:[^=]*[.])?protected[.]com)",                                                                      true,  "domain=www.Protected.com"                     },
  {R"(apis.one.ex/ws/v3/mailboxes/@[.]id==(.+)/messages/@[.]id==(.+)/content/parts/@[.]id==(.+)/thumbnail(\d+))", 0,
   "apis.one.ex/ws/v3/mailboxes/@.id==m1/messages/@.id==n2/content/parts/@.id==p3/thumbnail42"                                                                          },
  {R"(([^/]+)/(.*)$)",                                                                                            false, ""                                             },
};
} // namespace

TEST_CASE("Rxp gives the same results with and without the JIT", "[rxp][jit]")
{
  for (auto const &c : CASES) {
    INFO("pattern " << c.pattern << " subject \"" << c.subject << "\"");
    auto jit    = parse(c.pattern, c.nc, true);
    auto interp = parse(c.pattern, c.nc, false);
    CHECK_FALSE(RxpProbe::jit_compiled(interp));
    CHECK(RxpProbe::jit_compiled(jit) == jit_compiles(c.pattern, c.nc));
    auto jmd = match_data(jit);
    auto imd = match_data(interp);
    int  jrc = jit(c.subject, jmd.get());
    int  irc = interp(c.subject, imd.get());
    CHECK(jrc == irc);
    CHECK(groups(jmd.get(), jrc) == groups(imd.get(), irc));
  }
}

TEST_CASE("Rxp matches long subjects with the JIT", "[rxp][jit]")
{
  auto rxp = parse("^(?:a|b)*c$", false, true);
  if (!RxpProbe::jit_compiled(rxp)) {
    SKIP("PCRE2 JIT is not available");
  }
  auto md = match_data(rxp);
  // Each repetition of the group leaves a backtracking frame. 10,000 characters exhaust the
  // default 32 KiB JIT stack but not the 1 MB one Rxp assigns, and 100,000 exhaust both, so
  // that match falls back to the interpreter, which keeps its frames on the heap. An interpreter
  // that recurses on the thread stack is not retried, so that match reports the JIT stack limit.
  std::string subject(10000, 'a');
  subject += 'c';
  CHECK(rxp(subject, md.get()) == 1);

  subject.assign(100000, 'a');
  subject += 'c';
  CHECK(rxp(subject, md.get()) == (interpreter_uses_heap() ? 1 : PCRE2_ERROR_JIT_STACKLIMIT));
}
