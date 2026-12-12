/** @file

    Unit tests for plugin.yaml parsing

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
#include <catch2/generators/catch_generators.hpp>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "proxy/Plugin.h"
#include "swoc/Errata.h"
#include "tscore/Diags.h"

namespace
{
class TempYAML
{
public:
  explicit TempYAML(const std::string &content)
  {
    // Unique per instance: test cases run as separate, concurrent ctest processes,
    // so a fixed name would let one case delete another's file mid-read.
    static std::atomic<unsigned> seq{0};

    _path = std::filesystem::temp_directory_path() /
            ("test_plugin_yaml." + std::to_string(getpid()) + "." + std::to_string(seq++) + ".yaml");
    std::ofstream f(_path);
    f << content;
  }

  ~TempYAML()
  {
    std::error_code ec; // Best effort: cleanup must not throw out of a destructor.
    std::filesystem::remove(_path, ec);
  }

  const char *
  path() const
  {
    return _path.c_str();
  }

private:
  std::filesystem::path _path;
};

/// A temporary path unique to this process and @a tag.
std::filesystem::path
temp_path(const std::string &tag)
{
  return std::filesystem::temp_directory_path() / ("test_plugin_yaml." + std::to_string(getpid()) + "." + tag + ".yaml");
}

/// A unique temporary path that is removed, whatever it became, on scope exit.
class TempPath
{
public:
  explicit TempPath(const std::string &tag) : _path(temp_path(tag)) {}

  ~TempPath()
  {
    std::error_code ec;
    std::filesystem::remove_all(_path, ec);
  }

  const char *
  path() const
  {
    return _path.c_str();
  }

private:
  std::filesystem::path _path;
};
} // namespace

TEST_CASE("parse_plugin_yaml - minimal valid config", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: stats_over_http.so
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].path == "stats_over_http.so");
  CHECK(result.value[0].enabled == true);
  CHECK(result.value[0].load_order == -1);
  CHECK(result.value[0].params.empty());
  CHECK(result.value[0].config_literal.empty());
}

TEST_CASE("parse_plugin_yaml - all fields populated", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: abuse.so
    enabled: true
    load_order: 100
    params:
      - etc/trafficserver/abuse.config
      - --verbose
      - --debug
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].path == "abuse.so");
  CHECK(result.value[0].enabled == true);
  CHECK(result.value[0].load_order == 100);
  REQUIRE(result.value[0].params.size() == 3);
  CHECK(result.value[0].params[0] == "etc/trafficserver/abuse.config");
  CHECK(result.value[0].params[1] == "--verbose");
  CHECK(result.value[0].params[2] == "--debug");
}

TEST_CASE("parse_plugin_yaml - enabled false", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: debug_plugin.so
    enabled: false
  - path: stats_over_http.so
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 2);
  CHECK(result.value[0].enabled == false);
  CHECK(result.value[1].enabled == true);
}

TEST_CASE("parse_plugin_yaml - load_order sorting", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: third.so
    load_order: 300
  - path: first.so
    load_order: 100
  - path: second.so
    load_order: 200
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 3);
  CHECK(result.value[0].path == "first.so");
  CHECK(result.value[1].path == "second.so");
  CHECK(result.value[2].path == "third.so");
}

TEST_CASE("parse_plugin_yaml - ordered before unordered", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: unordered_first.so
  - path: unordered_second.so
  - path: ordered.so
    load_order: 50
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 3);
  CHECK(result.value[0].path == "ordered.so");
  CHECK(result.value[1].path == "unordered_first.so");
  CHECK(result.value[2].path == "unordered_second.so");
}

TEST_CASE("parse_plugin_yaml - stable sort preserves sequence order on ties", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: b.so
    load_order: 100
  - path: a.so
    load_order: 100
  - path: c.so
    load_order: 100
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 3);
  CHECK(result.value[0].path == "b.so");
  CHECK(result.value[1].path == "a.so");
  CHECK(result.value[2].path == "c.so");
}

TEST_CASE("parse_plugin_yaml - inline config literal (scalar)", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: header_rewrite.so
    config: |
      cond %{SEND_RESPONSE_HDR_HOOK}
         set-header X-Debug "true"
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].path == "header_rewrite.so");
  CHECK(result.value[0].config_literal.find("set-header X-Debug") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - inline config rejects structured YAML mapping", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: txn_box.so
    config:
      when: proxy-req
      do:
        - set-header:
            name: X-Forwarded-For
            value: inbound-addr-remote
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
}

TEST_CASE("parse_plugin_yaml - inline config rejects structured YAML sequence", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: custom.so
    config:
      - rule1
      - rule2
      - rule3
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
}

TEST_CASE("parse_plugin_yaml - missing path field", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - enabled: true
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("missing required 'path' field") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - malformed entry is a config error", "[plugin_yaml]")
{
  // Each case has a good first entry, so the error must name entry #2.
  auto content = GENERATE(as<std::string>{},
                          // A bare scalar instead of a mapping.
                          "plugins:\n  - path: good.so\n  - libfoo.so\n",
                          // Values of the wrong type.
                          "plugins:\n  - path: good.so\n  - path: libfoo.so\n    enabled: maybe\n",
                          "plugins:\n  - path: good.so\n  - path: libfoo.so\n    load_order: x\n",
                          "plugins:\n  - path: good.so\n  - path: [libfoo.so]\n",
                          "plugins:\n  - path: good.so\n  - path: libfoo.so\n    params:\n      - {a: b}\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("plugin entry #2:") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - path with no value is missing", "[plugin_yaml]")
{
  // yaml-cpp converts a null to the string "null", which would become the path.
  auto content = GENERATE(as<std::string>{}, "plugins:\n  - path: good.so\n  - path:\n",
                          "plugins:\n  - path: good.so\n  - path: ~\n    enabled: true\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("plugin entry #2 missing required 'path' field") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - params that is not a list of values", "[plugin_yaml]")
{
  // Each case has a good first entry, so the error must name entry #2.
  auto [content, expected] = GENERATE(table<std::string, std::string>({
    // A scalar or a mapping instead of a list.
    {"plugins: [{path: good.so}, {path: libfoo.so, params: --verbose}]\n",       "plugin entry #2: 'params' must be a list"  },
    {"plugins: [{path: good.so}, {path: libfoo.so, params: {verbose: true}}]\n", "plugin entry #2: 'params' must be a list"  },
    // A list item with no value.
    {"plugins: [{path: good.so}, {path: libfoo.so, params: [--verbose, ~]}]\n",  "plugin entry #2: 'params' item #2 is empty"},
  }));

  CAPTURE(content, expected);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == expected);
}

TEST_CASE("parse_plugin_yaml - params with no value passes no arguments", "[plugin_yaml]")
{
  // A params key whose items are all commented out is the same as an empty list.
  TempYAML yaml("plugins:\n  - path: libfoo.so\n    params:\n#      - --verbose\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].params.empty());
}

TEST_CASE("parse_plugin_yaml - negative load_order is a config error", "[plugin_yaml]")
{
  // A negative value reads as unset, so the plugin would load after every
  // ordered plugin instead of before them.
  TempYAML yaml("plugins:\n  - path: good.so\n  - path: first.so\n    load_order: -1\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("plugin entry #2: 'load_order' must not be negative") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - load_order zero is accepted", "[plugin_yaml]")
{
  // Zero is the lowest valid value, so it loads before an unordered plugin.
  TempYAML yaml("plugins:\n  - path: unordered.so\n  - path: first.so\n    load_order: 0\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 2);
  CHECK(result.value[0].path == "first.so");
  CHECK(result.value[0].load_order == 0);
  CHECK(result.value[1].path == "unordered.so");
}

TEST_CASE("parse_plugin_yaml - missing plugins key", "[plugin_yaml]")
{
  TempYAML yaml(R"(
something_else:
  - path: foo.so
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("missing or invalid 'plugins' sequence") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - repeated plugins key is a config error", "[plugin_yaml]")
{
  // A lookup returns only the first value, so the plugins in a later list
  // would not load, whatever the first value is.
  auto [content, line] = GENERATE(table<std::string, int>({
    {"plugins: []\nplugins:\n  - path: foo.so\n",                              2},
    {"plugins:\nplugins:\n  - path: foo.so\n",                                 2},
    {"plugins:\n  - path: foo.so\nplugins:\n  - path: bar.so\n",               3},
    {"plugins:\n  - path: foo.so\nother: 1\n\"plugins\":\n  - path: bar.so\n", 4},
  }));

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == "'plugins' key repeated at line " + std::to_string(line));
}

TEST_CASE("parse_plugin_yaml - repeated key in a plugin entry is a config error", "[plugin_yaml]")
{
  // A lookup returns only the first value, so a second value would be dropped
  // unseen: a later "enabled: false" would not disable the plugin.
  auto [content, key, line] = GENERATE(table<std::string, std::string, int>({
    {"plugins:\n  - path: good.so\n  - path: a.so\n    path: b.so\n",                        "path",       4},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    enabled: true\n    enabled: false\n", "enabled",    5},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    load_order: 1\n    load_order: 2\n",  "load_order", 5},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    params: [-a]\n    params: [-b]\n",    "params",     5},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    config: one\n    \"config\": two\n",  "config",     5},
  }));

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == "plugin entry #2: '" + key + "' key repeated at line " + std::to_string(line));
}

TEST_CASE("parse_plugin_yaml - inline config with no text is a config error", "[plugin_yaml]")
{
  // No inline file is written for an empty config, so the plugin would get its
  // first param where it expects the file.
  auto [content, expected] = GENERATE(table<std::string, std::string>({
    {"plugins:\n  - path: good.so\n  - path: a.so\n    config:\n    params: [-v]\n",   "plugin entry #2: 'config' has no value"},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    config: ~\n",                   "plugin entry #2: 'config' has no value"},
    {"plugins:\n  - path: good.so\n  - path: a.so\n    config: \"\"\n",                "plugin entry #2: 'config' is empty"    },
    {"plugins:\n  - path: good.so\n  - path: a.so\n    config: |\n    params: [-v]\n", "plugin entry #2: 'config' is empty"    },
  }));

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == expected);
}

TEST_CASE("parse_plugin_yaml - an error fails whatever the default severity is", "[plugin_yaml]")
{
  // ok() compares the errata's severity with FAILURE_SEVERITY, and a note with
  // no severity of its own takes DEFAULT_SEVERITY, which the process sets.
  struct RestoreSeverity {
    swoc::Errata::Severity saved = swoc::Errata::DEFAULT_SEVERITY;
    ~RestoreSeverity() { swoc::Errata::DEFAULT_SEVERITY = saved; }
  } restore;
  REQUIRE(swoc::Errata::FAILURE_SEVERITY > swoc::Errata::Severity{0});
  swoc::Errata::DEFAULT_SEVERITY = swoc::Errata::Severity{0};

  auto content = GENERATE(as<std::string>{}, "plugins: 1\n", "plugins:\n  - path: a.so\n    enabled: maybe\n");
  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  CHECK_FALSE(result.ok());
}

TEST_CASE("parse_plugin_yaml - document is not a map", "[plugin_yaml]")
{
  // plugin.config lines pasted into plugin.yaml parse as one plain scalar, and
  // subscripting a scalar throws. A top-level sequence is not a map either.
  auto content = GENERATE(as<std::string>{}, "header_rewrite.so rules.conf\nfoo.so\n", "- path: foo.so\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("missing or invalid 'plugins' sequence") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - invalid YAML syntax", "[plugin_yaml]")
{
  TempYAML yaml("plugins:\n  - path: foo.so\n  bad indent here\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("failed to parse") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - empty first document followed by plugins is a config error", "[plugin_yaml]")
{
  // YAML::Load() returns only the first document, so a null first document
  // would load none of the plugins the second one names.
  auto content = GENERATE(as<std::string>{}, "---\n---\nplugins:\n  - path: foo.so\n", "~\n---\nplugins:\n  - path: foo.so\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == "YAML document #2 is not empty, documents after the first must be empty");
}

TEST_CASE("parse_plugin_yaml - nonempty second document is a config error", "[plugin_yaml]")
{
  // Whatever a later document holds would be dropped, whether a map, a
  // sequence or a scalar.
  auto [content, doc] = GENERATE(table<std::string, int>({
    {"plugins:\n  - path: foo.so\n---\nplugins:\n  - path: bar.so\n",      2},
    {"plugins:\n  - path: foo.so\n---\n---\nplugins:\n  - path: bar.so\n", 3},
    {"plugins:\n  - path: foo.so\n---\n- path: bar.so\n",                  2},
    {"plugins:\n  - path: foo.so\n---\nbar.so arg\n",                      2},
  }));

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) ==
        "YAML document #" + std::to_string(doc) + " is not empty, documents after the first must be empty");
}

TEST_CASE("parse_plugin_yaml - empty documents after the first are accepted", "[plugin_yaml]")
{
  // A trailing "---" or "..." holds nothing that could be dropped.
  auto content = GENERATE(as<std::string>{}, "plugins:\n  - path: foo.so\n---\n", "plugins:\n  - path: foo.so\n---\n---\n",
                          "plugins:\n  - path: foo.so\n...\n", "plugins:\n  - path: foo.so\n...\n---\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].path == "foo.so");
}

TEST_CASE("parse_plugin_yaml - malformed second document is a config error", "[plugin_yaml]")
{
  TempYAML yaml("plugins:\n  - path: foo.so\n---\nplugins:\n  - path: [unclosed\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("failed to parse") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - stray token after a document is a config error", "[plugin_yaml]")
{
  // yaml-cpp reads a token that cannot start a node as an empty document and
  // leaves it in place, so the document walk must stop rather than loop.
  auto content =
    GENERATE(as<std::string>{}, "plugins:\n  - path: foo.so\n--- ,\n", "plugins:\n  - path: foo.so\n...\n ,\n", " ,\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("failed to parse") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - one document with start and end markers", "[plugin_yaml]")
{
  TempYAML yaml("---\nplugins:\n  - path: foo.so\n...\n");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 1);
  CHECK(result.value[0].path == "foo.so");
}

TEST_CASE("parse_plugin_yaml - empty plugins list", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins: []
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  CHECK(result.value.empty());
}

TEST_CASE("parse_plugin_yaml - a file that names no plugins", "[plugin_yaml]")
{
  // An empty file, a comment-only file, a file of only empty documents, and a
  // plugins key with every entry commented out all load no plugins, the same
  // as plugins: [].
  auto content = GENERATE(as<std::string>{}, "", "# no plugins yet\n", "---\n---\n", "plugins:\n#  - path: foo.so\n");

  CAPTURE(content);
  TempYAML yaml(content);

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  CHECK(result.value.empty());
}

TEST_CASE("parse_plugin_yaml - multiple plugins mixed features", "[plugin_yaml]")
{
  TempYAML yaml(R"(
plugins:
  - path: stats_over_http.so

  - path: abuse.so
    params:
      - etc/trafficserver/abuse.config

  - path: header_rewrite.so
    params:
      - etc/trafficserver/header_rewrite.config

  - path: experimental.so
    enabled: false
    params:
      - --verbose
)");

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE(result.ok());
  REQUIRE(result.value.size() == 4);

  CHECK(result.value[0].path == "stats_over_http.so");
  CHECK(result.value[0].params.empty());

  CHECK(result.value[1].path == "abuse.so");
  REQUIRE(result.value[1].params.size() == 1);
  CHECK(result.value[1].params[0] == "etc/trafficserver/abuse.config");

  CHECK(result.value[2].path == "header_rewrite.so");
  REQUIRE(result.value[2].params.size() == 1);
  CHECK(result.value[2].params[0] == "etc/trafficserver/header_rewrite.config");

  CHECK(result.value[3].path == "experimental.so");
  CHECK(result.value[3].enabled == false);
}

TEST_CASE("parse_plugin_yaml - directory is a config error", "[plugin_yaml]")
{
  // A directory passes the existence check at startup. The file type check
  // rejects it before any read so the error names the cause.
  TempPath dir("dir");
  REQUIRE(std::filesystem::create_directory(dir.path()));

  auto result = parse_plugin_yaml(dir.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("not a regular file") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - FIFO is a config error", "[plugin_yaml]")
{
  // A blocking open of a FIFO for reading waits until a writer opens it, so
  // startup would hang unless the file is opened without blocking and rejected.
  TempPath fifo("fifo");
  REQUIRE(mkfifo(fifo.path(), 0600) == 0);

  // Should the open block, opening the write end releases the reader, so the
  // test fails instead of hanging until the ctest timeout. A non-blocking open
  // for writing succeeds only while a reader has the FIFO open, so the first
  // attempt waits 300 ms, far longer than the reader's own brief non-blocking
  // open takes.
  std::atomic<bool> done{false};
  std::atomic<bool> released{false};
  std::thread       watchdog([&fifo, &done, &released] {
    for (int i = 0; i < 30 && !done; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 0; i < 20 && !done; ++i) {
      if (int fd = open(fifo.path(), O_WRONLY | O_NONBLOCK); fd >= 0) {
        released = true;
        close(fd);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  struct Join {
    std::thread       &thread;
    std::atomic<bool> &done;
    ~Join()
    {
      done = true;
      if (thread.joinable()) {
        thread.join();
      }
    }
  } join{watchdog, done};

  auto result = parse_plugin_yaml(fifo.path());
  done        = true;
  watchdog.join();

  // The reader must not have needed the watchdog to get past open().
  CHECK_FALSE(released);
  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("not a regular file") != std::string::npos);
}

#if defined(__linux__)
TEST_CASE("parse_plugin_yaml - read error is a config error", "[plugin_yaml]")
{
  // /proc/self/mem is a regular file whose offset 0 is unmapped, so the first
  // read() fails with EIO. The message must carry that error rather than treat
  // the failure as end of file.
  auto result = parse_plugin_yaml("/proc/self/mem");

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == std::string("failed to read: ") + strerror(EIO));
}
#endif

TEST_CASE("parse_plugin_yaml - symbolic link to a missing file is a config error", "[plugin_yaml]")
{
  // open() follows the link and fails as for no file, so the message must say
  // the link is there and its target is not.
  TempPath link("dangling");
  std::filesystem::create_symlink(std::string(link.path()) + ".missing", link.path());

  auto result = parse_plugin_yaml(link.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) ==
        std::string("failed to open: ") + strerror(ENOENT) + " (the target of the symbolic link is missing)");
}

TEST_CASE("parse_plugin_yaml - nonexistent file", "[plugin_yaml]")
{
  auto result = parse_plugin_yaml("/tmp/nonexistent_plugin_yaml_test.yaml");

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()).find("failed to open: No such file or directory") != std::string::npos);
}

TEST_CASE("parse_plugin_yaml - a file this user cannot read is a config error", "[plugin_yaml]")
{
  TempYAML yaml("plugins:\n  - path: foo.so\n");
  REQUIRE(chmod(yaml.path(), 0) == 0);
  if (access(yaml.path(), R_OK) == 0) {
    SKIP("this user can read a file with mode 0");
  }

  auto result = parse_plugin_yaml(yaml.path());

  REQUIRE_FALSE(result.ok());
  CHECK(std::string(result.errata.front().text()) == std::string("failed to open: ") + strerror(EACCES));
}

namespace
{
/// A temporary config directory for the inline config tests.
class TempConfigDir
{
public:
  explicit TempConfigDir(const std::string &tag) : _path(temp_path(tag)) { std::filesystem::create_directory(_path); }

  ~TempConfigDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(_path, ec);
  }

  const std::string &
  path() const
  {
    return _path;
  }

private:
  std::string _path;
};

PluginYAMLEntry
inline_entry(const std::string &text)
{
  PluginYAMLEntry entry;
  entry.path           = "xdebug.so";
  entry.config_literal = text;
  return entry;
}

std::string
read_file(const std::string &path)
{
  std::ifstream f(path);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::vector<std::string>
check_files_in(const std::string &dir)
{
  std::vector<std::string> names;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (auto name = entry.path().filename().string(); name.find(".check.") != std::string::npos) {
      names.push_back(name);
    }
  }
  return names;
}
} // namespace

// verify_config does not take the server's process lock, so a traffic_server
// can start, and sweep the config directory, while a check's plugin has yet
// to open its inline file. Run in one process, this also fails if the check
// used fcntl() locks, which do not stop a cleanup in the same process.
TEST_CASE("inline config - startup cleanup keeps a running check's file", "[plugin_yaml]")
{
  TempConfigDir     dir("inline_running_check");
  InlineConfigFiles check(dir.path(), true);

  auto written = check.write(inline_entry("set-header X-Check 1\n"), 1);
  REQUIRE(written.ok());
  CHECK(std::filesystem::path(written.value).filename().string().starts_with(".xdebug_inline_1.check."));

  cleanup_inline_configs(dir.path());

  REQUIRE(std::filesystem::exists(written.value));
  CHECK(read_file(written.value) == "set-header X-Check 1\n");
}

// A starting traffic_server is a separate process: run cleanup in a child so
// the test does not rely on how locks behave within one process.
TEST_CASE("inline config - cleanup in another process keeps a running check's file", "[plugin_yaml]")
{
  TempConfigDir     dir("inline_running_check_fork");
  InlineConfigFiles check(dir.path(), true);

  auto written = check.write(inline_entry("x\n"), 1);
  REQUIRE(written.ok());
  // The check's plugin opens and closes its file, which would release an
  // fcntl() lock the check held.
  REQUIRE(read_file(written.value) == "x\n");

  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    cleanup_inline_configs(dir.path());
    std::error_code ec;
    _exit(std::filesystem::exists(written.value, ec) ? 0 : 1);
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  CHECK(std::filesystem::exists(written.value));
}

TEST_CASE("inline config - startup cleanup removes leftover files", "[plugin_yaml]")
{
  TempConfigDir dir("inline_leftovers");
  auto          make = [&dir](const std::string &name) {
    std::string path = dir.path() + "/" + name;
    std::ofstream(path) << "x\n";
    return path;
  };
  // A check that crashed leaves its file unlocked.
  auto ended_check = make(".xdebug_inline_1.check.Ab12Cd.conf");
  auto startup     = make(".xdebug_inline_2.conf");
  auto other       = make("records.yaml");
  // Names that only look like inline files stay.
  auto no_dot   = make("hdr_inline_rules.conf");
  auto not_conf = make(".xdebug_inline_1.conf.bak");
  // A link, which no check makes, is removed and its target stays.
  auto target = make("target.txt");
  auto link   = dir.path() + "/.xdebug_inline_4.check.Ij56Kl.conf";
  std::filesystem::create_symlink(target, link);
  // One sweep keeps a running check's file and still removes the others.
  InlineConfigFiles check(dir.path(), true);
  auto              running = check.write(inline_entry("x\n"), 5);
  REQUIRE(running.ok());

  cleanup_inline_configs(dir.path());

  CHECK_FALSE(std::filesystem::exists(ended_check));
  CHECK_FALSE(std::filesystem::exists(startup));
  CHECK_FALSE(std::filesystem::exists(std::filesystem::symlink_status(link)));
  CHECK(std::filesystem::exists(target));
  CHECK(std::filesystem::exists(other));
  CHECK(std::filesystem::exists(no_dot));
  CHECK(std::filesystem::exists(not_conf));
  CHECK(std::filesystem::exists(running.value));
}

// Only the user that ran a check can read its file, so a file this
// traffic_server cannot read may be another user's running check.
TEST_CASE("inline config - startup cleanup keeps a check file it cannot read", "[plugin_yaml]")
{
  TempConfigDir dir("inline_unreadable");
  std::string   path = dir.path() + "/.xdebug_inline_1.check.Ef34Gh.conf";
  std::ofstream(path) << "x\n";
  REQUIRE(chmod(path.c_str(), 0) == 0);
  if (access(path.c_str(), R_OK) == 0) {
    SKIP("this user can read a file with mode 0");
  }

  cleanup_inline_configs(dir.path());

  CHECK(std::filesystem::exists(path));
}

TEST_CASE("inline config - a write to a missing directory is an error", "[plugin_yaml]")
{
  TempConfigDir dir("inline_missing_dir");
  auto          missing = dir.path() + "/missing";
  for (bool is_check : {false, true}) {
    InlineConfigFiles files(missing, is_check);
    auto              written = files.write(inline_entry("x\n"), 1);
    CHECK_FALSE(written.ok());
  }
}

TEST_CASE("inline config - a check removes its files when it is done", "[plugin_yaml]")
{
  TempConfigDir dir("inline_check_done");
  std::string   path;
  {
    InlineConfigFiles check(dir.path(), true);
    auto              written = check.write(inline_entry("x\n"), 1);
    REQUIRE(written.ok());
    path = written.value;
    REQUIRE(std::filesystem::exists(path));
  }
  CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("inline config - startup writes and replaces its own file", "[plugin_yaml]")
{
  TempConfigDir dir("inline_startup");
  std::string   path;
  {
    InlineConfigFiles startup(dir.path(), false);
    auto              written = startup.write(inline_entry("a longer first text\n"), 3);
    REQUIRE(written.ok());
    path = written.value;
    CHECK(path == dir.path() + "/.xdebug_inline_3.conf");
    REQUIRE(startup.write(inline_entry("second\n"), 3).ok());
  }
  // Startup's files stay for the running plugins.
  CHECK(read_file(path) == "second\n");
}

// Startup creates its file with mode 0644 under the process umask, so a
// restrictive umask keeps inline text from other users. A check's copy of the
// same text must not be readable by anyone startup's file is hidden from.
TEST_CASE("inline config - a check's file is no more readable than startup's", "[plugin_yaml]")
{
  auto          mask = GENERATE(mode_t{0077}, mode_t{0027}, mode_t{0022});
  TempConfigDir dir("inline_check_mode");

  mode_t            saved = umask(mask);
  InlineConfigFiles startup(dir.path(), false);
  InlineConfigFiles check(dir.path(), true);
  auto              from_startup = startup.write(inline_entry("secret\n"), 1);
  auto              from_check   = check.write(inline_entry("secret\n"), 1);
  umask(saved);
  REQUIRE(from_startup.ok());
  REQUIRE(from_check.ok());

  struct stat startup_st, check_st;
  REQUIRE(stat(from_startup.value.c_str(), &startup_st) == 0);
  REQUIRE(stat(from_check.value.c_str(), &check_st) == 0);
  const mode_t startup_mode = startup_st.st_mode & 0777;
  const mode_t check_mode   = check_st.st_mode & 0777;
  INFO("umask 0" << std::oct << mask << ", startup 0" << startup_mode << ", check 0" << check_mode);
  CHECK((check_mode & ~startup_mode) == 0);
  CHECK((check_mode & 0077) == 0);
}

// ink_fatal() ends the process with this status.
constexpr int fatal_exit_status = 70;

// Fatal() ends the process with _exit(), so no destructor runs. A plugin's
// own thread can call it, not only the thread that wrote the files.
TEST_CASE("inline config - a plugin's Fatal() removes the check's files", "[plugin_yaml]")
{
  TempConfigDir dir("inline_check_fatal");
  constexpr int write_failed = 3;

  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    InlineConfigFiles check(dir.path(), true);
    auto              written = check.write(inline_entry("x\n"), 1);
    if (!written.ok() || !std::filesystem::exists(written.value)) {
      _exit(write_failed);
    }
    std::thread([] { Fatal("a plugin stopped the config check"); }).join();
    _exit(write_failed);
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == fatal_exit_status);
  CHECK(check_files_in(dir.path()).empty());
}

// A process that a plugin forks inherits a copy of the check's file list but
// did not make the files, so its Fatal() leaves them to the check.
TEST_CASE("inline config - Fatal() in a plugin's child keeps the check's files", "[plugin_yaml]")
{
  TempConfigDir     dir("inline_check_fatal_child");
  InlineConfigFiles check(dir.path(), true);
  auto              written = check.write(inline_entry("x\n"), 1);
  REQUIRE(written.ok());

  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    Fatal("a plugin's child process stopped");
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == fatal_exit_status);
  CHECK(std::filesystem::exists(written.value));
}

namespace
{
DiagsCleanupFunc earlier_cleanup = nullptr;

/// A cleanup function installed after a check's, keeping the check's as its prior one.
void
later_cleanup()
{
  if (earlier_cleanup != nullptr) {
    earlier_cleanup();
  }
}
} // namespace

// Diags has one cleanup function. A second check must not put its own back in
// front of a later one that already calls it, or each would call the other
// until the stack ran out.
TEST_CASE("inline config - a second check keeps a later Diags cleanup function", "[plugin_yaml]")
{
  TempConfigDir dir("inline_check_cleanup_chain");
  constexpr int write_failed = 3;

  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    // Optimized builds can turn the two functions calling each other into a
    // loop that never ends; the alarm makes that fail the test, not hang it.
    alarm(30);
    InlineConfigFiles first(dir.path(), true);
    earlier_cleanup       = diags()->cleanup_func;
    diags()->cleanup_func = later_cleanup;
    InlineConfigFiles second(dir.path(), true);
    if (!first.write(inline_entry("a\n"), 1).ok() || !second.write(inline_entry("b\n"), 2).ok()) {
      _exit(write_failed);
    }
    Fatal("a plugin stopped the config check");
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == fatal_exit_status);
  CHECK(check_files_in(dir.path()).empty());
}
