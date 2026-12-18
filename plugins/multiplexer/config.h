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

#pragma once

#include <span>
#include <string>
#include <vector>

namespace multiplexer_ns
{
/** Settings of one remap rule. */
struct Config {
  /** Hosts each multiplexed request is copied to, in the order the rule lists them. */
  std::vector<std::string> origins;
  /** When true, POST and PUT requests are never multiplexed. */
  bool skipPostPut = false;
  /** Percentage, from 0 to 100, of eligible requests that are multiplexed. */
  double samplePercent = 100.0;
};

/** Fill @a config from the rule's @c pparam arguments.

    An argument that starts with @c proxy.config.multiplexer. is a setting; every other argument is an origin host.

    @param[in] args The rule's arguments after its from and to URLs.
    @param[in,out] config Receives the settings; origins are appended in rule order.
    @param[out] error On failure, why the rule was refused, naming the offending argument.
    @return @c true when every argument was accepted, @c false when a setting is unknown, malformed or given twice, or an
    origin is empty or contains '=' or whitespace. Refusing the rule keeps a mistyped setting from being taken as a host name, which
   would leave the rule copying every request.
 */
bool parseConfig(std::span<const char *const> args, Config &config, std::string &error);

/** Decide whether one request is multiplexed.

    Taking the random source as a function lets a rule at 0% or 100% decide without paying for a draw, and lets tests supply
    the draw.

    @param[in] samplePercent The rule's sample percentage, from 0 to 100.
    @param[in] draw Returns a value drawn uniformly from [0, 1). Called at most once.
    @return @c true when the request is copied, that is when the draw falls below @a samplePercent / 100.
 */
bool isSampled(double samplePercent, double (*draw)());
} // namespace multiplexer_ns
