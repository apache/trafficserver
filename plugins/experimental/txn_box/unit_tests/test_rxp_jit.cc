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

  /// Match with the JIT alone, on the default stack if @a stack_max is 0, else on a stack of up to @a stack_max bytes.
  static int
  jit_match(Rxp const &rxp, std::string const &subject, pcre2_match_data *md, size_t stack_max)
  {
    auto code    = (rxp.*(&RxpProbe::_rxp)).get();
    auto s       = reinterpret_cast<PCRE2_SPTR>(subject.data());
    auto context = pcre2_match_context_create(nullptr);
    REQUIRE(context != nullptr);
    auto stack = stack_max ? pcre2_jit_stack_create(32 * 1024, stack_max, nullptr) : nullptr;
    REQUIRE((stack_max == 0 || stack != nullptr));
    pcre2_jit_stack_assign(context, nullptr, stack);
    int rc = pcre2_match(code, s, subject.size(), 0, 0, md, stack_max ? context : nullptr);
    if (stack != nullptr) {
      pcre2_jit_stack_free(stack);
    }
    pcre2_match_context_free(context);
    return rc;
  }

  /// Run the retry Rxp makes on a larger JIT stack.
  static int
  large_stack_match(Rxp const &rxp, std::string const &subject, pcre2_match_data *md)
  {
    return (rxp.*(&RxpProbe::match_on_large_jit_stack))(subject, md);
  }
};

/// PCRE2 before 10.30 can recurse on the thread stack in the interpreter. Rxp then does not
/// retry a match that exhausted the JIT stack.
bool
interpreter_uses_heap()
{
  uint32_t stack_p = 1;
  return pcre2_config(PCRE2_CONFIG_STACKRECURSE, &stack_p) < 0 || stack_p == 0;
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
    auto jit    = parse(c.pattern, c.nc, Rxp::USE_JIT);
    auto interp = parse(c.pattern, c.nc, !Rxp::USE_JIT);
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

TEST_CASE("Rxp retries a match that exhausts the JIT stack", "[rxp][jit]")
{
  auto rxp = parse("^((?:a|b)*)c$", false, Rxp::USE_JIT);
  if (!RxpProbe::jit_compiled(rxp)) {
    SKIP("PCRE2 JIT is not available");
  }
  auto md = match_data(rxp);
#if PCRE2_MAJOR > 10 || PCRE2_MINOR >= 30
  REQUIRE(interpreter_uses_heap());
#endif
  // Each repetition of the group leaves a backtracking frame. 10,000 characters exhaust the default
  // 32 KiB JIT stack but fit in 1 MiB, so Rxp retries on a larger JIT stack.
  std::string mid(10000, 'a');
  mid += 'c';
  REQUIRE(RxpProbe::jit_match(rxp, mid, md.get(), 0) == PCRE2_ERROR_JIT_STACKLIMIT);
  CHECK(RxpProbe::large_stack_match(rxp, mid, md.get()) == 2);
  CHECK(pcre2_get_ovector_pointer(md.get())[3] == 10000);
  CHECK(rxp(mid, md.get()) == 2);
  CHECK(pcre2_get_ovector_pointer(md.get())[3] == 10000);
  // 100,000 characters exhaust 1 MiB too, so Rxp falls back to the interpreter, which keeps its frames
  // on the heap. An interpreter that recurses on the thread stack is not retried, so that match
  // reports the JIT stack limit.
  std::string big(100000, 'a');
  big += 'c';
  REQUIRE(RxpProbe::large_stack_match(rxp, big, md.get()) == PCRE2_ERROR_JIT_STACKLIMIT);
  int rc = rxp(big, md.get());
  CHECK(rc == (interpreter_uses_heap() ? 2 : PCRE2_ERROR_JIT_STACKLIMIT));
  if (rc == 2) {
    CHECK(pcre2_get_ovector_pointer(md.get())[3] == 100000);
  }
}
