/** @file

  Unit tests for multiplexer remap rule argument parsing and sampling.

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

#include <cmath>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

using multiplexer_ns::Config;
using multiplexer_ns::isSampled;
using multiplexer_ns::parseConfig;

namespace
{
struct Parsed {
  bool        ok;
  Config      config;
  std::string error;
};

Parsed
parse(const std::vector<const char *> &args)
{
  Parsed parsed;
  parsed.ok = parseConfig(args, parsed.config, parsed.error);
  return parsed;
}
} // namespace

TEST_CASE("Rules without a sample setting multiplex every request", "[multiplexer][config]")
{
  auto const parsed = parse({"host1.example.com", "host2.example.com"});

  REQUIRE(parsed.ok);
  CHECK(parsed.config.samplePercent == 100.0);
  CHECK(parsed.config.skipPostPut == false);
  CHECK(parsed.config.origins == std::vector<std::string>{"host1.example.com", "host2.example.com"});
}

TEST_CASE("The sample setting accepts a percentage with or without a percent sign", "[multiplexer][config]")
{
  auto const [text, expected] = GENERATE(table<const char *, double>({
    {"proxy.config.multiplexer.sample=10%",   10.0 },
    {"proxy.config.multiplexer.sample=10",    10.0 },
    {"proxy.config.multiplexer.sample=0",     0.0  },
    {"proxy.config.multiplexer.sample=0%",    0.0  },
    {"proxy.config.multiplexer.sample=100%",  100.0},
    {"proxy.config.multiplexer.sample=0.5%",  0.5  },
    {"proxy.config.multiplexer.sample=.25",   0.25 },
    {"proxy.config.multiplexer.sample=12.5%", 12.5 },
  }));
  CAPTURE(text);

  auto const parsed = parse({"host1.example.com", text});

  REQUIRE(parsed.ok);
  CHECK(parsed.config.samplePercent == expected);
  CHECK(parsed.config.origins == std::vector<std::string>{"host1.example.com"});
}

TEST_CASE("A malformed sample setting is refused instead of becoming an origin", "[multiplexer][config]")
{
  auto const text =
    GENERATE("proxy.config.multiplexer.sample=", "proxy.config.multiplexer.sample=%", "proxy.config.multiplexer.sample=.",
             "proxy.config.multiplexer.sample=101", "proxy.config.multiplexer.sample=100.1%", "proxy.config.multiplexer.sample=-1",
             "proxy.config.multiplexer.sample=+5", "proxy.config.multiplexer.sample=ten", "proxy.config.multiplexer.sample=10%%",
             "proxy.config.multiplexer.sample=10 ", "proxy.config.multiplexer.sample= 10", "proxy.config.multiplexer.sample=1.2.3",
             "proxy.config.multiplexer.sample=1e1", "proxy.config.multiplexer.sample=0x10", "proxy.config.multiplexer.sample=nan",
             "proxy.config.multiplexer.sample=inf", "proxy.config.multiplexer.sample");
  CAPTURE(text);

  auto const parsed = parse({"host1.example.com", text});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find(text) != std::string::npos);
}

TEST_CASE("skip_post_put takes 1 or 0", "[multiplexer][config]")
{
  CHECK(parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=1"}).config.skipPostPut == true);

  auto const off = parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=0"});
  REQUIRE(off.ok);
  CHECK(off.config.skipPostPut == false);
  CHECK(off.config.origins == std::vector<std::string>{"host1.example.com"});

  CHECK_FALSE(parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=yes"}).ok);
}

TEST_CASE("A misspelled multiplexer setting is refused instead of becoming an origin", "[multiplexer][config]")
{
  auto const parsed = parse({"host1.example.com", "proxy.config.multiplexer.sampel=10%"});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find("proxy.config.multiplexer.sampel=10%") != std::string::npos);
  CHECK(parsed.error.find("unknown setting") != std::string::npos);
}

TEST_CASE("Settings may appear anywhere among the origins", "[multiplexer][config]")
{
  auto const parsed = parse(
    {"proxy.config.multiplexer.sample=5", "host1.example.com", "proxy.config.multiplexer.skip_post_put=1", "host2.example.com"});

  REQUIRE(parsed.ok);
  CHECK(parsed.config.samplePercent == 5.0);
  CHECK(parsed.config.skipPostPut == true);
  CHECK(parsed.config.origins == std::vector<std::string>{"host1.example.com", "host2.example.com"});
}

TEST_CASE("Sampling at 0% never multiplexes", "[multiplexer][sample]")
{
  auto const draw = GENERATE(0.0, 0.5, std::nextafter(1.0, 0.0));
  CAPTURE(draw);

  CHECK_FALSE(isSampled(0.0, draw));
}

TEST_CASE("Sampling at 100% always multiplexes", "[multiplexer][sample]")
{
  auto const draw = GENERATE(0.0, 0.5, std::nextafter(1.0, 0.0));
  CAPTURE(draw);

  CHECK(isSampled(100.0, draw));
}

TEST_CASE("A draw below the sample fraction multiplexes", "[multiplexer][sample]")
{
  CHECK(isSampled(25.0, 0.0));
  CHECK(isSampled(25.0, 0.2499));
  CHECK_FALSE(isSampled(25.0, 0.25));
  CHECK_FALSE(isSampled(25.0, 0.9));
}
