/** @file

  Parsing of the multiplexer remap rule arguments, and the per-request sampling decision.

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

#include "config.h"

#include <cstdlib>
#include <string_view>

namespace multiplexer_ns
{
namespace
{
  constexpr std::string_view SETTING_PREFIX{"proxy.config.multiplexer."};
  constexpr std::string_view SKIP_POST_PUT{"skip_post_put"};
  constexpr std::string_view SAMPLE{"sample"};

  /** Parse a percentage from 0 to 100 written as digits with at most one decimal point and an optional trailing '%'.

      The character check runs before strtod because strtod also accepts signs, whitespace, exponents, hex, "inf" and "nan", none of
      which an operator means when writing a sample rate.
   */
  bool
  parsePercent(std::string_view text, double &percent)
  {
    if (text.ends_with('%')) {
      text.remove_suffix(1);
    }
    bool seen_point = false;
    bool seen_digit = false;
    for (char const c : text) {
      if (c >= '0' && c <= '9') {
        seen_digit = true;
      } else if (c == '.' && !seen_point) {
        seen_point = true;
      } else {
        return false;
      }
    }
    if (!seen_digit) {
      return false;
    }
    std::string const digits{text};
    double const      parsed = std::strtod(digits.c_str(), nullptr);
    if (parsed < 0.0 || parsed > 100.0) {
      return false;
    }
    percent = parsed;
    return true;
  }

  /** Apply one setting, given without its prefix, to @a config.

      @return @c nullptr on success, otherwise why the setting was rejected.
   */
  const char *
  applySetting(std::string_view setting, Config &config)
  {
    auto const equals = setting.find('=');
    auto const name   = setting.substr(0, equals);
    auto const value  = equals == std::string_view::npos ? std::string_view{} : setting.substr(equals + 1);
    if (name == SKIP_POST_PUT) {
      if (value != "1" && value != "0") {
        return "skip_post_put takes 0 or 1";
      }
      config.skipPostPut = value == "1";
      return nullptr;
    }
    if (name == SAMPLE) {
      return parsePercent(value, config.samplePercent) ? nullptr : "sample takes a percentage from 0 to 100";
    }
    return "unknown setting";
  }
} // namespace

bool
parseConfig(std::span<const char *const> args, Config &config, std::string &error)
{
  for (std::string_view const arg : args) {
    if (!arg.starts_with(SETTING_PREFIX)) {
      // No host name contains '=', so an argument with one is a setting written without its exact prefix, such as
      // "sample=10%" or an upper-case name. Taking it as a host would copy every request to a host that does not exist.
      if (arg.find('=') != std::string_view::npos) {
        error = "invalid host '";
        error.append(arg);
        error.append("': settings are written proxy.config.multiplexer.<name>=<value>");
        return false;
      }
      config.origins.emplace_back(arg);
      continue;
    }
    if (const char *const reason = applySetting(arg.substr(SETTING_PREFIX.size()), config); reason != nullptr) {
      error = "invalid setting '";
      error.append(arg);
      error.append("': ");
      error.append(reason);
      return false;
    }
  }
  return true;
}

bool
isSampled(double samplePercent, double (*draw)())
{
  if (samplePercent >= 100.0) {
    return true;
  }
  if (samplePercent <= 0.0) {
    return false;
  }
  return draw() * 100.0 < samplePercent;
}
} // namespace multiplexer_ns
