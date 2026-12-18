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

double nextDraw  = 0.0;
int    drawCount = 0;

double
fakeDraw()
{
  ++drawCount;
  return nextDraw;
}

bool
sampledWith(double samplePercent, double draw)
{
  nextDraw  = draw;
  drawCount = 0;
  return isSampled(samplePercent, fakeDraw);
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

TEST_CASE("The sample setting accepts whole and fractional percentages, with or without a percent sign", "[multiplexer][config]")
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
  // A refused value never lands in the config, so every Config the parser fills stays within 0 to 100.
  CHECK(parsed.config.samplePercent == 100.0);
}

TEST_CASE("skip_post_put takes 1 or 0", "[multiplexer][config]")
{
  auto const on = parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=1"});
  REQUIRE(on.ok);
  CHECK(on.config.skipPostPut == true);

  auto const off = parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=0"});
  REQUIRE(off.ok);
  CHECK(off.config.skipPostPut == false);
  CHECK(off.config.origins == std::vector<std::string>{"host1.example.com"});

  CHECK_FALSE(parse({"host1.example.com", "proxy.config.multiplexer.skip_post_put=yes"}).ok);
}

TEST_CASE("A misspelled multiplexer setting is refused instead of becoming an origin", "[multiplexer][config]")
{
  auto const text = GENERATE("proxy.config.multiplexer.sampel=10%", "proxy.config.multiplexer.samplex=10");
  CAPTURE(text);

  auto const parsed = parse({"host1.example.com", text});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find(text) != std::string::npos);
  CHECK(parsed.error.find("unknown setting") != std::string::npos);
}

TEST_CASE("A setting written without its exact prefix is refused instead of becoming an origin", "[multiplexer][config]")
{
  auto const text =
    GENERATE("sample=10%", "multiplexer.sample=10", "PROXY.CONFIG.MULTIPLEXER.SAMPLE=10", "proxy.config.multiplexor.sample=10");
  CAPTURE(text);

  auto const parsed = parse({"host1.example.com", text});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find(text) != std::string::npos);
}

TEST_CASE("An origin that cannot be a host name is refused", "[multiplexer][config]")
{
  auto const [text, reason] = GENERATE(table<const char *, const char *>({
    {"",                    "cannot be empty"          },
    {"host1.example.com ",  "cannot contain whitespace"},
    {" host1.example.com",  "cannot contain whitespace"},
    {"host1 example.com",   "cannot contain whitespace"},
    {"host1.example.com\t", "cannot contain whitespace"},
  }));
  CAPTURE(text);

  auto const parsed = parse({"host2.example.com", text});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find("invalid host '" + std::string{text} + "'") != std::string::npos);
  CHECK(parsed.error.find(reason) != std::string::npos);
}

TEST_CASE("A setting given twice is refused instead of keeping the last value", "[multiplexer][config]")
{
  auto const [first, second, reason] = GENERATE(table<const char *, const char *, const char *>({
    {"proxy.config.multiplexer.sample=50",       "proxy.config.multiplexer.sample=5",        "sample is set more than once"       },
    {"proxy.config.multiplexer.sample=50",       "proxy.config.multiplexer.sample=50",       "sample is set more than once"       },
    {"proxy.config.multiplexer.skip_post_put=1", "proxy.config.multiplexer.skip_post_put=0", "skip_post_put is set more than once"},
  }));
  CAPTURE(first, second);

  auto const parsed = parse({first, "host1.example.com", second});

  CHECK_FALSE(parsed.ok);
  CHECK(parsed.error.find(second) != std::string::npos);
  CHECK(parsed.error.find(reason) != std::string::npos);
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

TEST_CASE("Sampling at 0% never multiplexes and never draws", "[multiplexer][sample]")
{
  auto const draw = GENERATE(0.0, 0.5, std::nextafter(1.0, 0.0));
  CAPTURE(draw);

  CHECK_FALSE(sampledWith(0.0, draw));
  CHECK(drawCount == 0);
}

TEST_CASE("Sampling at 100% always multiplexes and never draws", "[multiplexer][sample]")
{
  auto const draw = GENERATE(0.0, 0.5, 1.0);
  CAPTURE(draw);

  CHECK(sampledWith(100.0, draw));
  CHECK(drawCount == 0);
}

TEST_CASE("Only a draw below the sample fraction multiplexes", "[multiplexer][sample]")
{
  CHECK(sampledWith(25.0, 0.0));
  CHECK(drawCount == 1);
  CHECK(sampledWith(25.0, 0.2499));
  CHECK_FALSE(sampledWith(25.0, 0.25));
  CHECK_FALSE(sampledWith(25.0, 0.9));
  CHECK(sampledWith(0.5, 0.0049));
  CHECK_FALSE(sampledWith(0.5, 0.005));
  CHECK(sampledWith(99.9, 0.998));
  CHECK_FALSE(sampledWith(99.9, 0.999));
}
