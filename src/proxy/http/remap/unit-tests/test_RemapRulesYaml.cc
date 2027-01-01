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
#include "proxy/hdrs/MethodMatch.h"
#include "proxy/http/remap/RemapConfig.h"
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
#include <catch2/generators/catch_generators.hpp>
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

namespace
{

/// Write @a config to @a filename in the temporary directory. The file name picks the format.
swoc::file::path
write_test_file(std::string const &config, std::string const &filename)
{
  auto          path = swoc::file::temp_directory_path() / swoc::file::path(filename);
  std::ofstream f(path.c_str(), std::ios::trunc);

  f.write(config.data(), config.size());
  return path;
}

/// Look up @a host over plain HTTP and return the mapping it hits, or @c nullptr.
url_mapping *
lookup_http(UrlRewrite &urlrw, std::string_view host, UrlMappingContainer &urlmap)
{
  EasyURL url("http://" + std::string{host});

  if (!urlrw.forwardMappingLookup(&url.url, 80, host.data(), host.size(), urlmap)) {
    return nullptr;
  }
  return urlmap.getMapping();
}

constexpr bool METHOD_LISTED     = true;  ///< The filter restricts the method.
constexpr bool METHOD_NOT_LISTED = false; ///< The filter does not name the method.

} // namespace

SCENARIO("Loading remap rules keeps their remap.config semantics", "[proxy][remap]")
{
  // An include registers the included file for reloads; there is no file manager in this test.
  load_remap_file_cb = [](const char *, const char *) {};

  GIVEN("A named filter defined before an include")
  {
    auto           fragment = write_test_file(R"RMCFG(
      remap:
        - type: map
          from:
            url: http://included.example.com
          to:
            url: http://origin.example.com
    )RMCFG",
                                              "remap-include-fragment.yaml");
    auto           config   = write_test_file(std::string{R"RMCFG(
      remap:
        - define_filter:
            deny_put:
              action: set_deny
              method: PUT
        - include: )RMCFG"} + fragment.string() +
                                                R"RMCFG(
        - activate_filter: deny_put
        - type: map
          from:
            url: http://main.example.com
          to:
            url: http://origin.example.com
    )RMCFG",
                                              "remap-include-main.yaml");
    ts::PostScript cleanup([&]() -> void {
      std::filesystem::remove(fragment.c_str());
      std::filesystem::remove(config.c_str());
    });

    UrlRewrite urlrw;
    urlrw.set_remap_yaml(true);

    THEN("the filter survives the include and applies to the later rule")
    {
      REQUIRE(urlrw.BuildTable(config.c_str()) == TS_SUCCESS);
      REQUIRE(urlrw.rule_count() == 2);

      UrlMappingContainer urlmap;
      auto const         *mapping = lookup_http(urlrw, "main.example.com", urlmap);
      REQUIRE(mapping != nullptr);
      REQUIRE(mapping->filter != nullptr);
      CHECK(mapping->filter->allow_flag == 0);
    }
  }

  GIVEN("A named filter extended by a second definition")
  {
    auto           config = write_test_file(R"RMCFG(
      remap:
        - define_filter:
            guard:
              action: set_deny
              method: DELETE
        - define_filter:
            guard:
              method: PUT
        - activate_filter: guard
        - type: map
          from:
            url: http://guarded.example.com
          to:
            url: http://origin.example.com
    )RMCFG",
                                            "remap-filter-extend.yaml");
    ts::PostScript cleanup([&]() -> void { std::filesystem::remove(config.c_str()); });

    UrlRewrite urlrw;
    urlrw.set_remap_yaml(true);
    REQUIRE(urlrw.BuildTable(config.c_str()) == TS_SUCCESS);

    UrlMappingContainer urlmap;
    auto const         *mapping = lookup_http(urlrw, "guarded.example.com", urlmap);
    REQUIRE(mapping != nullptr);
    REQUIRE(mapping->filter != nullptr);
    auto const *filter = mapping->filter;

    struct MethodCase {
      char const *description; ///< What the case exercises.
      char const *method;      ///< A method the filter might name.
      bool        is_listed;   ///< Whether the merged filter restricts @c method.
    };

    auto const test = GENERATE(values<MethodCase>({
      {"first definition",   "DELETE", METHOD_LISTED    },
      {"second definition",  "PUT",    METHOD_LISTED    },
      {"in neither of them", "GET",    METHOD_NOT_LISTED},
    }));
    CAPTURE(test.description, test.method);

    THEN("both definitions' methods and the first one's action apply")
    {
      CHECK(filter->allow_flag == 0);
      int const idx = acl_config_method_index(test.method);
      REQUIRE(idx >= 0);
      CHECK(filter->standard_method_lookup[idx] == test.is_listed);
    }
  }

  GIVEN("A rule with a single cache volume")
  {
    auto           config = write_test_file(R"RMCFG(
      remap:
        - type: map
          volume: 4
          from:
            url: http://volume.example.com
          to:
            url: http://origin.example.com
    )RMCFG",
                                            "remap-scalar-volume.yaml");
    ts::PostScript cleanup([&]() -> void { std::filesystem::remove(config.c_str()); });

    UrlRewrite urlrw;
    urlrw.set_remap_yaml(true);

    THEN("the volume is applied")
    {
      REQUIRE(urlrw.BuildTable(config.c_str()) == TS_SUCCESS);
      UrlMappingContainer urlmap;
      auto const         *mapping = lookup_http(urlrw, "volume.example.com", urlmap);
      REQUIRE(mapping != nullptr);
      CHECK(mapping->getVolume() == "4");
    }
  }

  GIVEN("A map_with_referer rule with several referer patterns")
  {
    auto           config = write_test_file(R"RMCFG(
      remap:
        - type: map_with_referer
          from:
            url: http://referer.example.com
          to:
            url: http://origin.example.com
          redirect:
            url: http://deny.example.com
            regex:
              - "~evil[.]example"
              - ".*"
    )RMCFG",
                                            "remap-referer-order.yaml");
    ts::PostScript cleanup([&]() -> void { std::filesystem::remove(config.c_str()); });

    UrlRewrite urlrw;
    urlrw.set_remap_yaml(true);

    THEN("the patterns are matched in the order written")
    {
      REQUIRE(urlrw.BuildTable(config.c_str()) == TS_SUCCESS);
      UrlMappingContainer urlmap;
      auto const         *mapping = lookup_http(urlrw, "referer.example.com", urlmap);
      REQUIRE(mapping != nullptr);
      REQUIRE(mapping->referer_list != nullptr);
      CHECK(mapping->referer_list->negative);
      REQUIRE(mapping->referer_list->next != nullptr);
      CHECK(std::string_view{mapping->referer_list->next->referer} == ".*");
    }
  }

  GIVEN("A remap.config rule repeating @src_ip_category with mixed-case option names")
  {
    auto           config = write_test_file(R"RMCFG(
map http://category.example.com http://origin.example.com @Action=allow @Src_IP_Category=ACME_INTERNAL @src_ip_category=ACME_PARTNER
)RMCFG",
                                            "remap-category.config");
    ts::PostScript cleanup([&]() -> void { std::filesystem::remove(config.c_str()); });

    UrlRewrite urlrw;

    THEN("the rule loads with both categories")
    {
      REQUIRE(urlrw.BuildTable(config.c_str()) == TS_SUCCESS);
      UrlMappingContainer urlmap;
      auto const         *mapping = lookup_http(urlrw, "category.example.com", urlmap);
      REQUIRE(mapping != nullptr);
      REQUIRE(mapping->filter != nullptr);
      CHECK(mapping->filter->allow_flag == 1);
      CHECK(mapping->filter->src_ip_category_cnt == 2);
    }
  }

  GIVEN("A remap.config rule with a misspelled ACL option")
  {
    auto           config = write_test_file(R"RMCFG(
map http://typo.example.com http://origin.example.com @action=allow @src-ip=10.0.0.0/8
)RMCFG",
                                            "remap-typo.config");
    ts::PostScript cleanup([&]() -> void { std::filesystem::remove(config.c_str()); });

    UrlRewrite urlrw;

    THEN("the load fails instead of dropping the address")
    {
      CHECK(urlrw.BuildTable(config.c_str()) != TS_SUCCESS);
    }
  }
}
