/**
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

  Copyright 2019, Oath Inc.
*/

#include "txn_box/common.h"
#include "txn_box/Rxp_code.h"

using swoc::Errata;
using swoc::Rv;
using swoc::TextView;

namespace
{
/// Per thread match context with a JIT stack larger than the 32 KiB default, as the core
/// regular expression support uses, so long subjects rarely exhaust it.
class JitMatchContext
{
public:
  JitMatchContext()
  {
    _ctx   = pcre2_match_context_create(nullptr);
    _stack = pcre2_jit_stack_create(4096, 1024 * 1024, nullptr); // 1 page min and 1 MB max
    if (_ctx != nullptr && _stack != nullptr) {
      pcre2_jit_stack_assign(_ctx, nullptr, _stack);
    }
  }
  ~JitMatchContext()
  {
    pcre2_match_context_free(_ctx);
    pcre2_jit_stack_free(_stack);
  }
  JitMatchContext(JitMatchContext const &)            = delete;
  JitMatchContext &operator=(JitMatchContext const &) = delete;

  static pcre2_match_context *
  get()
  {
    thread_local JitMatchContext instance;
    return instance._ctx;
  }

private:
  pcre2_match_context *_ctx   = nullptr;
  pcre2_jit_stack     *_stack = nullptr;
};

/// @return @c true if the interpreter keeps its backtracking frames on the heap. PCRE2 10.30 and
/// later always do. Older releases are usually built to recurse on the thread stack instead, so a
/// subject long enough to exhaust the JIT stack would overflow the thread stack in the interpreter.
bool
interpreter_uses_heap()
{
  static bool const heap_p = [] {
    uint32_t stack_p = 1;
    return pcre2_config(PCRE2_CONFIG_STACKRECURSE, &stack_p) >= 0 && stack_p == 0;
  }();
  return heap_p;
}
} // namespace

Rv<Rxp>
Rxp::parse(TextView const &str, Options const &options, bool jit_p)
{
  int      errc    = 0;
  size_t   err_off = 0;
  uint32_t rxp_opt = 0;
  if (options.f.nc) {
    rxp_opt = PCRE2_CASELESS;
  }
  auto result = pcre2_compile(reinterpret_cast<unsigned const char *>(str.data()), str.size(), rxp_opt, &errc, &err_off, nullptr);
  if (nullptr == result) {
    PCRE2_UCHAR err_buff[128];
    auto        err_size = pcre2_get_error_message(errc, err_buff, sizeof(err_buff));
    return Errata(S_ERROR, R"(Failed to parse regular expression - error "{}" [{}] at offset {} in "{}".)",
                  TextView(reinterpret_cast<char const *>(err_buff), err_size), errc, err_off, str);
  }
  if (jit_p) {
    // A failure here, including no JIT support, leaves the interpreter in use.
    pcre2_jit_compile(result, PCRE2_JIT_COMPLETE);
  }
  return {result};
};

int
Rxp::operator()(swoc::TextView text, pcre2_match_data *match) const
{
  auto subject = reinterpret_cast<PCRE2_SPTR>(text.data());
  auto mctx    = JitMatchContext::get();
  auto result  = pcre2_match(_rxp.get(), subject, text.size(), 0, 0, match, mctx);
  if (result == PCRE2_ERROR_JIT_STACKLIMIT && interpreter_uses_heap()) {
    // Retry with the interpreter, which keeps its backtracking frames on the heap instead.
    result = pcre2_match(_rxp.get(), subject, text.size(), 0, PCRE2_NO_JIT, match, mctx);
  }
  return result;
}

size_t
Rxp::capture_count() const
{
  uint32_t count  = 0;
  auto     result = pcre2_pattern_info(_rxp.get(), PCRE2_INFO_CAPTURECOUNT, &count);
  return result == 0 ? count + 1 : 0; // output doesn't reflect capture group 0, apparently.
}
