/** @file

  Unit tests for a class that deals with remap rules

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

  @section details Details

  Implements code necessary for Reverse Proxy which mostly consists of
  general purpose hostname substitution in URLs.

 */

#include "proxy/hdrs/HdrHeap.h"
#include "proxy/http/remap/RemapYamlConfig.h"
#include "proxy/http/remap/UrlMapping.h"
#include "proxy/http/remap/UrlRewrite.h"
#include "records/RecordsConfig.h"
#include "swoc/swoc_file.h"
#include "ts/apidefs.h"
#include "tscore/BaseLogFile.h"
#include "tsutil/PostScript.h"

#include <filesystem>
#include <fstream>
#include <memory>

#include <catch2/catch_test_macros.hpp> /* catch unit-test framework */
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <catch2/interfaces/catch_interfaces_config.hpp>

struct TestListener : Catch::EventListenerBase {
  using EventListenerBase::EventListenerBase;

  void
  testRunStarting(Catch::TestRunInfo const & /* testRunInfo ATS_UNUSED */) override
  {
    Thread *main_thread = new EThread();
    main_thread->set_specific();

    DiagsPtr::set(new Diags("test_RemapRulesYaml", "*", "", new BaseLogFile("stderr")));
    diags()->show_location = SHOW_LOCATION_DEBUG;

    url_init();
    mime_init();
    http_init();
    Layout::create();
    RecProcessInit(diags());
    LibRecordsConfigInit();
  }
};

CATCH_REGISTER_LISTENER(TestListener);

swoc::file::path
write_test_remap(const std::string &config, const std::string &tag)
{
  auto tmpdir = swoc::file::temp_directory_path();
  auto path   = tmpdir / swoc::file::path(tag + ".yaml");

  std::ofstream f(path.c_str(), std::ios::trunc);
  f.write(config.data(), config.size());
  f.close();

  return path;
}

SCENARIO("Parsing ACL named filters", "[proxy][remap]")
{
  GIVEN("Named filter definitions with multiple actions")
  {
    BUILD_TABLE_INFO bti{};
    ts::PostScript   acl_rules_defer([&]() -> void { bti.clear_acl_rules_list(); });
    UrlRewrite       rewrite{};

    bti.rewrite = &rewrite;

    WHEN("filter rule definition has multiple @action")
    {
      std::string    config = R"RMCFG(
      remap:
        - define_filter:
            deny_methods:
               action: [deny, allow]
               method: [CONNECT, PUT, DELETE]
      )RMCFG";
      auto           cpath  = write_test_remap(config, "test2");
      ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });
      THEN("The remap parse fails with an error")
      {
        REQUIRE(remap_parse_yaml_bti(cpath.c_str(), &bti) == false);
      }
    }

    WHEN("filter rule redefine has multiple @action")
    {
      std::string    config = R"RMCFG(
      remap:
        - define_filter:
            deny_methods:
               action: deny
               method: CONNECT
            deny_methods:
               action: allow
               method: [PUT, DELETE]
      )RMCFG";
      auto           cpath  = write_test_remap(config, "test2");
      ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });

      THEN("The rule uses the first action specified")
      {
        REQUIRE(remap_parse_yaml_bti(cpath.c_str(), &bti) == true);
        REQUIRE((bti.rules_list != nullptr && bti.rules_list->next == nullptr));
        REQUIRE((bti.rules_list != nullptr && bti.rules_list->allow_flag == false));
        ;
      }
    }
  }
}

struct EasyURL {
  URL      url;
  HdrHeap *heap;

  EasyURL(std::string_view s)
  {
    heap = new_HdrHeap();
    url.create(heap);
    url.parse(s);
  }
  // THREAD_FREE() reaches thread_freeup(), which asserts; Coverity resolves
  // _ink_assert() to the throwing definition in test_MIOBufferWriter.cc.
  // coverity[UNCAUGHT_EXCEPT:FALSE]
  ~EasyURL() { heap->destroy(); }
};

SCENARIO("Parsing UrlRewrite", "[proxy][remap]")
{
  GIVEN("A named remap rule without ips")
  {
    std::unique_ptr<UrlRewrite> urlrw = std::make_unique<UrlRewrite>();
    urlrw->set_remap_yaml(true);

    std::string config = R"RMCFG(
      remap:
        - define_filter:
            deny_methods:
               action: deny
               method: [CONNECT, PUT, DELETE]
        - activate_filter: deny_methods
        - type: map
          from:
            url: https://h1.example.com
          to:
            url: https://h2.example.com
        - deactivate_filter: deny_methods
  )RMCFG";

    auto           cpath = write_test_remap(config, "test1");
    ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });

    printf("wrote config to path: %s\n", cpath.c_str());
    int         rc = urlrw->BuildTable(cpath.c_str());
    EasyURL     url("https://h1.example.com");
    const char *host = "h1.example.com";

    THEN("the remap rules has an ip=all")
    {
      REQUIRE(rc == TS_SUCCESS);
      REQUIRE(urlrw->rule_count() == 1);
      UrlMappingContainer urlmap;

      REQUIRE(urlrw->forwardMappingLookup(&url.url, 443, host, strlen(host), urlmap));
      REQUIRE(urlmap.getMapping()->filter);
      REQUIRE(urlmap.getMapping()->filter->src_ip_cnt == 1);
      REQUIRE(urlmap.getMapping()->filter->src_ip_valid);
      REQUIRE(urlmap.getMapping()->filter->src_ip_array[0].match_all_addresses);
    }
  }
  GIVEN("map_with_recv_port keyword with a special URL scheme for Unix Domain Socket")
  {
    std::unique_ptr<UrlRewrite> urlrw = std::make_unique<UrlRewrite>();
    urlrw->set_remap_yaml(true);

    std::string config = R"RMCFG(
      remap:
        - type: map_with_recv_port
          from:
            url: http+unix://front.example.com
          to:
            url: http://origin.example.com
  )RMCFG";

    auto           cpath = write_test_remap(config, "unix-scheme");
    ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });
    printf("wrote config to path: %s\n", cpath.c_str());
    int         rc = urlrw->BuildTable(cpath.c_str());
    EasyURL     url("http+unix://front.example.com");
    const char *host = "front.example.com";

    THEN("only requests via unix domain socket matches")
    {
      // Checck if the rule is loaded
      REQUIRE(rc == TS_SUCCESS);
      REQUIRE(urlrw->rule_count() == 1);
      UrlMappingContainer urlmap;

      // The rule must not match if a port number is available (the request is made on IP interface)
      REQUIRE(urlrw->forwardMappingWithRecvPortLookup(&url.url, 80, host, strlen(host), urlmap) == false);
      // The rule must match if a port number is unavailable (the request is made on Unix Domain Socket)
      REQUIRE(urlrw->forwardMappingWithRecvPortLookup(&url.url, 0, host, strlen(host), urlmap) == true);
    }
  }
  GIVEN("map_with_recv_port keyword with a regular URL scheme")
  {
    std::unique_ptr<UrlRewrite> urlrw = std::make_unique<UrlRewrite>();
    urlrw->set_remap_yaml(true);

    std::string config = R"RMCFG(
    remap:
        - type: map_with_recv_port
          from:
            url: http://front.example.com
          to:
            url: http://origin.example.com
  )RMCFG";

    auto           cpath = write_test_remap(config, "regular-scheme");
    ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });
    printf("wrote config to path: %s\n", cpath.c_str());
    int         rc = urlrw->BuildTable(cpath.c_str());
    EasyURL     url("http://front.example.com");
    const char *host = "front.example.com";

    THEN("only request via IP interface matches")
    {
      // Checck if the rule is loaded
      REQUIRE(rc == TS_SUCCESS);
      REQUIRE(urlrw->rule_count() == 1);
      UrlMappingContainer urlmap;

      // The rule must match if a port number is available (the request is made on IP interface)
      REQUIRE(urlrw->forwardMappingWithRecvPortLookup(&url.url, 80, host, strlen(host), urlmap) == true);
      // The rule must not match if a port number is unavailable (the request is made on Unix Domain Socket)
      REQUIRE(urlrw->forwardMappingWithRecvPortLookup(&url.url, 0, host, strlen(host), urlmap) == false);
    }
  }
  GIVEN("YAML remap rules with unique, tag, and volume metadata")
  {
    std::unique_ptr<UrlRewrite> urlrw = std::make_unique<UrlRewrite>();
    urlrw->set_remap_yaml(true);

    std::string config = R"RMCFG(
      remap:
        - type: map
          unique: true
          tag: edge-tag
          volume:
            - 3
            - 4
          from:
            url: http://meta.example.com
          to:
            url: http://127.0.0.1:8080
  )RMCFG";

    auto           cpath = write_test_remap(config, "yaml-metadata");
    ts::PostScript file_cleanup([&]() -> void { std::filesystem::remove(cpath.c_str()); });
    int            rc = urlrw->BuildTable(cpath.c_str());
    EasyURL        url("http://meta.example.com");
    const char    *host = "meta.example.com";

    THEN("the metadata is applied to the loaded rule")
    {
      REQUIRE(rc == TS_SUCCESS);
      REQUIRE(urlrw->rule_count() == 1);

      UrlMappingContainer urlmap;
      REQUIRE(urlrw->forwardMappingLookup(&url.url, 80, host, strlen(host), urlmap));
      REQUIRE(urlmap.getMapping() != nullptr);
      CHECK(urlmap.getMapping()->unique);
      REQUIRE(urlmap.getMapping()->tag != nullptr);
      CHECK(std::string{urlmap.getMapping()->tag} == "edge-tag");
      CHECK(urlmap.getMapping()->getVolume() == "3,4");
    }
  }
}
