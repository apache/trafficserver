/** @file

  Parsing of the multiplexer remap rule arguments.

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

    An argument naming a @c proxy.config.multiplexer. setting configures the rule; any other argument is an origin.

    @return false, with @a error describing the offending argument, when a setting is unknown or its value is malformed. Refusing
    the rule matters because an unrecognized argument would otherwise be taken as an origin host name and the rule would copy
    every request.
 */
bool parseConfig(std::span<const char *const> args, Config &config, std::string &error);

/** Decide whether one request is multiplexed.

    @param samplePercent The rule's sample percentage.
    @param draw A value drawn uniformly from [0, 1).
 */
bool isSampled(double samplePercent, double draw);
} // namespace multiplexer_ns
