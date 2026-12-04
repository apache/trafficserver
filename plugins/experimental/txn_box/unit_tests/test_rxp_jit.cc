/** @file

  PCRE2 JIT and interpreter agreement for txn_box regular expressions.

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

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{
struct CodeDeleter {
  void
  operator()(pcre2_code *code)
  {
    pcre2_code_free(code);
  }
};
struct MatchDeleter {
  void
  operator()(pcre2_match_data *md)
  {
    pcre2_match_data_free(md);
  }
};
using Code      = std::unique_ptr<pcre2_code, CodeDeleter>;
using MatchData = std::unique_ptr<pcre2_match_data, MatchDeleter>;

// A match context with the 1 MB JIT stack Rxp uses.
struct JitContext {
  pcre2_match_context *ctx   = pcre2_match_context_create(nullptr);
  pcre2_jit_stack     *stack = pcre2_jit_stack_create(4096, 1024 * 1024, nullptr);
  JitContext() { pcre2_jit_stack_assign(ctx, nullptr, stack); }
  ~JitContext()
  {
    pcre2_match_context_free(ctx);
    pcre2_jit_stack_free(stack);
  }
};

bool
jit_available()
{
  uint32_t jit = 0;
  return pcre2_config(PCRE2_CONFIG_JIT, &jit) >= 0 && jit != 0;
}

// Compile as Rxp::parse does, with JIT when @a jit_p.
Code
compile(std::string_view pattern, uint32_t options, bool jit_p)
{
  int        errc    = 0;
  PCRE2_SIZE err_off = 0;
  Code       code{pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()), pattern.size(), options, &errc, &err_off, nullptr)};
  if (code && jit_p) {
    pcre2_jit_compile(code.get(), PCRE2_JIT_COMPLETE);
  }
  return code;
}

// Match as Rxp::operator() does, falling back to the interpreter on JIT stack exhaustion.
int
match(pcre2_code *code, std::string_view subject, pcre2_match_data *md, uint32_t options = 0)
{
  static JitContext jit;
  auto              text = reinterpret_cast<PCRE2_SPTR>(subject.data());
  int               rc   = pcre2_match(code, text, subject.size(), 0, options, md, jit.ctx);
  if (rc == PCRE2_ERROR_JIT_STACKLIMIT) {
    rc = pcre2_match(code, text, subject.size(), 0, options | PCRE2_NO_JIT, md, jit.ctx);
  }
  return rc;
}

std::vector<PCRE2_SIZE>
groups(pcre2_match_data *md, int rc)
{
  auto *ov = pcre2_get_ovector_pointer(md);
  return {ov, ov + 2 * (rc > 0 ? rc : 0)};
}

struct Case {
  std::string_view pattern;
  uint32_t         options;
  std::string_view subject;
};

// Expressions from the txn_box tests and documentation, with matching and non-matching subjects.
Case const CASES[] = {
  {R"(^v1/video/channels/(.*)/subchannel/(.*))",                                                                  0,              "v1/video/channels/delain/subchannel/streaming"},
  {R"(^v1/video/channels/(.*)/subchannel/(.*))",                                                                  0,              "v1/video/channels/delain"                     },
  {R"(^(?:(.*?)[.])?mail(?:[.](.*?))?$)",                                                                         0,              "us.mail.example"                              },
  {R"(^(?:(.*?)[.])?mail(?:[.](.*?))?$)",                                                                         0,              "mailbox"                                      },
  {R"(^rxp/([^-]+)-key(?:/(.*))?)",                                                                               0,              "rxp/alpha-key/beta/gamma"                     },
  {R"(^channel=(?:(?:.* metal)|(?:.*symphonic.*)))",                                                              0,              "channel=dutch symphonic metal"                },
  {R"(^https?://([^/]+)/)",                                                                                       PCRE2_CASELESS, "HTTPS://Delain.Example/music"                 },
  {R"((.*?)[&;]emailaddress=[^&;]*(.*)$)",                                                                        PCRE2_CASELESS, "a=1&EmailAddress=x@y.z&b=2"                   },
  {R"(^(.*)%26emailAddress%3D.*?(%26.*)?$)",                                                                      PCRE2_CASELESS, "q%3D1%26EMAILADDRESS%3Dx%40y%26r%3D2"         },
  {R"(domain=(?:[^=]*[.])?protected[.]com)",                                                                      PCRE2_CASELESS, "domain=www.Protected.com"                     },
  {R"(apis.one.ex/ws/v3/mailboxes/@[.]id==(.+)/messages/@[.]id==(.+)/content/parts/@[.]id==(.+)/thumbnail(\d+))", 0,
   "apis.one.ex/ws/v3/mailboxes/@.id==m1/messages/@.id==n2/content/parts/@.id==p3/thumbnail42"                                                                                   },
  {R"(([^/]+)/(.*)$)",                                                                                            0,              ""                                             },
};
} // namespace

TEST_CASE("Rxp JIT and interpreter agree", "[rxp][jit]")
{
  for (auto const &c : CASES) {
    INFO("pattern " << c.pattern << " subject \"" << c.subject << "\"");
    auto jit    = compile(c.pattern, c.options, true);
    auto interp = compile(c.pattern, c.options, false);
    REQUIRE(jit);
    REQUIRE(interp);
    if (jit_available()) {
      size_t jit_size = 0;
      REQUIRE(pcre2_pattern_info(jit.get(), PCRE2_INFO_JITSIZE, &jit_size) == 0);
      CHECK(jit_size > 0);
    }
    MatchData jmd{pcre2_match_data_create_from_pattern(jit.get(), nullptr)};
    MatchData imd{pcre2_match_data_create_from_pattern(interp.get(), nullptr)};
    int       jrc = match(jit.get(), c.subject, jmd.get());
    int       irc = match(interp.get(), c.subject, imd.get());
    CHECK(jrc == irc);
    CHECK(groups(jmd.get(), jrc) == groups(imd.get(), irc));
  }
}

TEST_CASE("Rxp falls back to the interpreter when the JIT stack runs out", "[rxp][jit]")
{
  if (!jit_available()) {
    SKIP("PCRE2 JIT is not available");
  }
  // Each repetition of the group leaves a backtracking frame, so a subject this long exhausts
  // even the 1 MB JIT stack, while the interpreter keeps its frames on the heap.
  std::string subject(200000, 'a');
  subject         += 'c';
  auto       code  = compile("^(?:a|b)*c$", 0, true);
  MatchData  md{pcre2_match_data_create_from_pattern(code.get(), nullptr)};
  auto       text = reinterpret_cast<PCRE2_SPTR>(subject.data());
  JitContext jit;
  REQUIRE(pcre2_match(code.get(), text, subject.size(), 0, 0, md.get(), jit.ctx) == PCRE2_ERROR_JIT_STACKLIMIT);
  CHECK(match(code.get(), subject, md.get()) == 1);
}

TEST_CASE("Rxp JIT stack covers subjects the default stack does not", "[rxp][jit]")
{
  if (!jit_available()) {
    SKIP("PCRE2 JIT is not available");
  }
  // Long enough to exhaust the default 32 KiB JIT stack but well within 1 MB.
  std::string subject(10000, 'a');
  subject         += 'c';
  auto       code  = compile("^(?:a|b)*c$", 0, true);
  MatchData  md{pcre2_match_data_create_from_pattern(code.get(), nullptr)};
  auto       text = reinterpret_cast<PCRE2_SPTR>(subject.data());
  JitContext jit;
  REQUIRE(pcre2_match(code.get(), text, subject.size(), 0, 0, md.get(), nullptr) == PCRE2_ERROR_JIT_STACKLIMIT);
  CHECK(pcre2_match(code.get(), text, subject.size(), 0, 0, md.get(), jit.ctx) == 1);
}
