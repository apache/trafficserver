/** @file

  Catch based unit tests for YamlSNIConfig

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

#ifndef LIBINKNET_UNIT_TEST_DIR
#error please set LIBINKNET_UNIT_TEST_DIR
#endif

#define _STR(s)  #s
#define _XSTR(s) _STR(s)

#include <string>
#include <string_view>
#include <sstream>
#include <algorithm>

#include "swoc/bwf_base.h"
#include <netinet/in.h>
#include <cstdlib>
#include <unistd.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "iocore/net/YamlSNIConfig.h"
#include "tscore/ink_config.h"

static void
check_port_range(const YamlSNIConfig::Item &item, in_port_t min_expected, in_port_t max_expected)
{
  CHECK(item.inbound_port_ranges.at(0).min() == min_expected);
  CHECK(item.inbound_port_ranges.at(0).max() == max_expected);
}

TEST_CASE("YamlSNIConfig sets port ranges appropriately")
{
  YamlSNIConfig conf{};
  swoc::Errata  zret{conf.loader(_XSTR(LIBINKNET_UNIT_TEST_DIR) "/sni_conf_test.yaml")};
  if (!zret.is_ok()) {
    std::stringstream errorstream;
    errorstream << zret;
    FAIL(errorstream.str());
  }
  REQUIRE(zret.is_ok());
  REQUIRE(conf.items.size() == 14);

  SECTION("If no ports were specified, port range should contain all ports.")
  {
    check_port_range(conf.items[0], 1, 65535);
  }

  SECTION("If one port range was specified, port range should match.")
  {
    SECTION("Ports 1-433.")
    {
      check_port_range(conf.items[1], 1, 433);
    }
    SECTION("Ports 8080-65535.")
    {
      check_port_range(conf.items[2], 8080, 65535);
    }
    SECTION("Port 433.")
    {
      check_port_range(conf.items[3], 433, 433);
    }
  }

  SECTION("If a port range was specified, it should not interfere with the fqdn.")
  {
    auto const &item{conf.items[1]};
    CHECK(item.fqdn == "someport.com");
  }

  SECTION("If no port range was specified, it should not interfere with the fqdn.")
  {
    auto const &item{conf.items[0]};
    CHECK(item.fqdn == "allports.com");
  }

  SECTION("If multiple port ranges were specified, all of them should be checked.")
  {
    auto const &item{conf.items[1]};
    CHECK(item.inbound_port_ranges.at(1).min() == 480);
    CHECK(item.inbound_port_ranges.at(1).max() == 488);
  }

  SECTION("If one port range was specified, "
          "there should only be one port range.")
  {
    CHECK(conf.items[2].inbound_port_ranges.size() == 1);
  }

  SECTION("Session ticket overrides are parsed.")
  {
    auto const &item{conf.items[10]};
    REQUIRE(item.ssl_ticket_enabled.has_value());
    CHECK(item.ssl_ticket_enabled.value() == 1);
    REQUIRE(item.ssl_ticket_number.has_value());
    CHECK(item.ssl_ticket_number.value() == 3);
  }

  SECTION("Raw public key settings are parsed.")
  {
    // verify_server_rpk_ca is deliberately not exercised here: SNIConfigParams resolves it against the
    // configured CA directory and probe-loads it, which a unit test can't stage. The loader
    // itself is covered directly in test_SSLRPKUtils.cc.
    auto const &item{conf.items[13]};
    CHECK(item.client_rpk_enabled);
  }

  SECTION("Raw public key settings default to off.")
  {
    auto const &item{conf.items[12]};
    CHECK_FALSE(item.client_rpk_enabled);
    CHECK(item.verify_server_rpk_ca.empty());
    CHECK(item.verify_client_rpk_ca.empty());
  }
}

TEST_CASE("YamlSNIConfig parses verify_client_rpk_ca with verify_client")
{
  // Kept out of sni_conf_test.yaml, which SNIConfigParams tests also load: SNIConfigParams loads the
  // key file, as it does for verify_server_rpk_ca, and a unit test can't stage it.
  YamlSNIConfig conf{};
  swoc::Errata  zret{conf.loader(_XSTR(LIBINKNET_UNIT_TEST_DIR) "/sni_conf_test_rpk_client.yaml")};

#if TS_USE_RPK
  REQUIRE(zret.is_ok());
  REQUIRE(conf.items.size() == 1);
  CHECK(conf.items[0].verify_client_level == 2);
  CHECK(conf.items[0].verify_client_rpk_ca == "client-rpk.pem");
#else
  // Ignoring the key would leave the entry trusting the global client CA, so a build that cannot
  // pin raw public keys refuses it.
  std::stringstream errorstream;

  errorstream << zret;
  CHECK(
    errorstream.str() ==
    "Error: exception - yaml-cpp: error at line 20, column 25: verify_client_rpk_ca requires RFC 7250 raw public key support\n");
#endif
}

TEST_CASE("YamlSNIConfig refuses verify_client_rpk_ca without verify_client")
{
  YamlSNIConfig     conf{};
  swoc::Errata      zret{conf.loader(_XSTR(LIBINKNET_UNIT_TEST_DIR) "/sni_conf_test_rpk_without_verify_client.yaml")};
  std::stringstream errorstream;

  errorstream << zret;
  CHECK(errorstream.str() ==
        "Error: exception - yaml-cpp: error at line 19, column 25: verify_client_rpk_ca requires verify_client\n");
}

TEST_CASE("YamlConfig handles bad ports appropriately.")
{
  YamlSNIConfig conf{};

  std::string port_str{GENERATE("0-1", "65535-65536", "8080-433", "yowzers-1", "1-yowzers2", "3-")};

  std::string filepath;
  swoc::bwprint(filepath, "{}/sni_conf_test_bad_port_{}.yaml", _XSTR(LIBINKNET_UNIT_TEST_DIR), port_str);

  CAPTURE(port_str, filepath);

  swoc::Errata      zret{conf.loader(filepath)};
  std::stringstream errorstream;
  errorstream << zret;

  std::string expected;
  swoc::bwprint(expected, "Error: exception - yaml-cpp: error at line 20, column 5: bad port range: {}\n", port_str);
  CHECK(errorstream.str() == expected);
}

namespace
{
// Load an sni.yaml holding one route whose value is written as value, which can
// be empty, and return the loader's error text, which is empty when the file
// loads.
std::string
load_route_value(std::string const &fqdn, std::string const &key, std::string const &value)
{
  char path[] = "/tmp/test_YamlSNIConfig_route_XXXXXX";
  int  fd     = mkstemp(path);
  REQUIRE(fd >= 0);
  std::string body = "sni:\n- fqdn: \"" + fqdn + "\"\n  " + key + ":" + (value.empty() ? "" : " " + value) + "\n";
  REQUIRE(write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size()));
  close(fd);

  YamlSNIConfig     conf{};
  std::stringstream errorstream;
  errorstream << conf.loader(path);
  unlink(path);
  return errorstream.str();
}

// Load an sni.yaml holding one route to destination, quoted.
std::string
load_route(std::string const &fqdn, std::string const &key, std::string const &destination)
{
  return load_route_value(fqdn, key, "\"" + destination + "\"");
}

std::string
bad_port_error(std::string const &fqdn, std::string const &destination)
{
  return "fqdn \"" + fqdn + "\": bad port in tunnel destination \"" + destination + "\"";
}

std::string
bad_group_error(std::string const &fqdn, std::string const &destination)
{
  return "fqdn \"" + fqdn + "\": bad match group in tunnel destination \"" + destination + "\"";
}

std::string
no_host_error(std::string const &fqdn, std::string const &destination)
{
  return "fqdn \"" + fqdn + "\": no host in tunnel destination \"" + destination + "\"";
}

std::string
no_destination_error(std::string const &fqdn, std::string const &key)
{
  return "fqdn \"" + fqdn + "\": " + key + " has no tunnel destination";
}
} // namespace

TEST_CASE("YamlSNIConfig accepts a tunnel destination port the tunnel reads as written")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  std::string destination{GENERATE("backend.example.com", "backend.example.com:1", "backend.example.com:443",
                                   "backend.example.com:65535", "backend.example.com:{inbound_local_port}",
                                   "backend.example.com:{proxy_protocol_port}", "[::1]:443", " [::1]:443", "[::1]", "::1",
                                   // Quoted, so a string and not a YAML null.
                                   "null")};

  CAPTURE(key, destination);
  CHECK(load_route("route.example.com", key, destination).empty());
}

TEST_CASE("YamlSNIConfig accepts a tunnel destination port filled in from a wildcard fqdn")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  auto [fqdn, destination] = GENERATE(table<std::string, std::string>({
    {"*.example.com", "$1.backend.example.com:443"},
    {"*.example.com", "backend.example.com:$1"    },
    {"*.example.com", "backend.example.com:4$1"   },
    {"*.example.*",   "backend.example.com:$2"    },
    {"*.example.com", "[::1]:$1"                  },
    {"*.example.*",   "$1.backend.$2:443"         },
  }));

  CAPTURE(key, fqdn, destination);
  CHECK(load_route(fqdn, key, destination).empty());
}

TEST_CASE("YamlSNIConfig rejects a tunnel destination port the tunnel would misread")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  auto [fqdn, destination] = GENERATE(table<std::string, std::string>({
    {"route.example.com", "backend.example.com:"                                         },
    {"route.example.com", "backend.example.com:0"                                        },
    {"route.example.com", "backend.example.com:65536"                                    },
    {"route.example.com", "backend.example.com:99999999999"                              },
    {"route.example.com", "backend.example.com:443x"                                     },
    {"route.example.com", "backend.example.com:-443"                                     },
    {"route.example.com", "backend.example.com:0443"                                     },
    {"route.example.com", "backend.example.com:08080"                                    },
    {"route.example.com", "backend.example.com:{inbound_port}"                           },
    {"route.example.com", "backend.example.com:{inbound_local_port}x"                    },
    {"route.example.com", "backend{inbound_local_port}"                                  },
    {"route.example.com", "::1:{inbound_local_port}"                                     },
    {"route.example.com", "{proxy_protocol_port}.example.com:443"                        },
    {"route.example.com", "a{proxy_protocol_port}.example.com:{inbound_local_port}"      },
    {"route.example.com", "backend.example.com:{inbound_local_port}{proxy_protocol_port}"},
    {"route.example.com", "[::1]:"                                                       },
    {"route.example.com", "[::1]:https"                                                  },
    {"route.example.com", "[::1]x"                                                       },
    {"route.example.com", "[::1]443"                                                     },
    {"route.example.com", " [::1]443"                                                    },
    {"route.example.com", "[::1"                                                         },
    {"route.example.com", "backend.example.com:$1"                                       },
    {"*.example.com",     "backend.example.com:$"                                        },
    {"*.example.com",     "backend.example.com:$x"                                       },
    {"*.example.com",     "backend.example.com:$1x"                                      },
    {"*.example.com",     "backend.example.com:x$1"                                      },
    {"*.example.com",     "backend.example.com:0$1"                                      },
    {"*.example.com",     "backend.example.com:70000$1"                                  },
    {"*.example.com",     "backend.example.com:$1$1"                                     },
    {"*.example.com",     "[::1]$1"                                                      },
    {"*.example.com",     "backend.example.com:$0"                                       },
    {"*.example.com",     "backend.example.com:$2"                                       },
    {"*.example.com",     "backend.example.com:$10"                                      },
    {"*.example.com",     "backend.example.com:$4294967296"                              },
    {"a.*.example.com",   "backend.example.com:$1"                                       },
  }));

  CAPTURE(key, fqdn, destination);
  CHECK(load_route(fqdn, key, destination).find(bad_port_error(fqdn, destination)) != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects a match group in the host that the fqdn does not capture")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  auto [fqdn, destination] = GENERATE(table<std::string, std::string>({
    {"route.example.com", "$1.backend.example.com:443"},
    {"*.example.com",     "$0.backend.example.com:443"},
    {"*.example.com",     "$2.backend.example.com:443"},
    {"*.example.com",     "$2"                        },
  }));

  CAPTURE(key, fqdn, destination);
  auto const error = load_route(fqdn, key, destination);
  CHECK(error.find(bad_group_error(fqdn, destination)) != std::string::npos);
  CHECK(error.find("names no group") != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects a match group followed by anything but a dot, a colon or the end")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  std::string destination{GENERATE("$10.backend.example.com", "$1x.backend.example.com", "$1-backend.example.com:443")};

  CAPTURE(key, destination);
  auto const error = load_route("*.example.com", key, destination);
  CHECK(error.find(bad_group_error("*.example.com", destination)) != std::string::npos);
  CHECK(error.find("is not one digit followed by") != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects a '$' that does not start a match group")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  auto [fqdn, destination] = GENERATE(table<std::string, std::string>({
    {"*.example.com",     "${1}.backend.example.com:443"},
    {"*.example.com",     "$.backend.example.com:443"   },
    {"*.example.com",     "backend$.example.com"        },
    {"route.example.com", "back$end.example.com:443"    },
    // A '$' after a group that fills in, at the end, before the port, and doubled.
    {"*.example.com",     "$1.back$end.example.com:443" },
    {"*.example.com",     "backend.example.com$"        },
    {"*.example.com",     "backend$x:443"               },
    {"*.example.com",     "$$1.backend.example.com:443" },
  }));

  CAPTURE(key, fqdn, destination);
  auto const error = load_route(fqdn, key, destination);
  CHECK(error.find(bad_group_error(fqdn, destination)) != std::string::npos);
  CHECK(error.find("is not followed by a match group number") != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects a tunnel destination with no host")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  std::string destination{GENERATE(":443", "[]:443", "[]", ":{inbound_local_port}")};

  CAPTURE(key, destination);
  CHECK(load_route("route.example.com", key, destination).find(no_host_error("route.example.com", destination)) !=
        std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects an empty tunnel destination")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  std::string destination{GENERATE("", " ")};

  CAPTURE(key, destination);
  CHECK(load_route("route.example.com", key, destination).find(no_host_error("route.example.com", destination)) !=
        std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects a null tunnel destination")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  // yaml-cpp gives a value tagged !!null back as a string of the text after the tag, so the loader
  // must read the tag to see that a tagged value names no destination, whatever text follows it.
  std::string value{GENERATE("", "~", "null", "!!null", "!!null \"\"", "!!null null", "!<tag:yaml.org,2002:null>",
                             "!!null backend.example.com:443")};

  CAPTURE(key, value);
  CHECK(load_route_value("route.example.com", key, value).find(no_destination_error("route.example.com", key)) !=
        std::string::npos);
}

TEST_CASE("YamlSNIConfig accepts a tunnel destination of \"null\" written as a string")
{
  std::string key{GENERATE("tunnel_route", "forward_route", "partial_blind_route")};
  std::string value{GENERATE("\"null\"", "!!str null")};

  CAPTURE(key, value);
  CHECK(load_route_value("route.example.com", key, value).empty());
}

namespace
{
/// A file with the addresses of an ip_allow setting, removed at the end of the test.
class AddressFile
{
public:
  explicit AddressFile(std::string_view content)
  {
    int const fd = mkstemp(_path);
    REQUIRE(fd >= 0);
    REQUIRE(write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
    close(fd);
  }
  ~AddressFile() { unlink(_path); }

  char const *
  path() const
  {
    return _path;
  }

private:
  char _path[64] = "/tmp/test_YamlSNIConfig_addresses_XXXXXX";
};

/// Load an entry with the ip_allow setting @a value, and return the error of the loader, which is empty if there is none.
std::string
load_ip_allow(std::string_view value)
{
  AddressFile const config{std::string{"sni:\n- fqdn: allow.example.com\n  ip_allow: "}.append(value).append("\n")};
  YamlSNIConfig     conf{};
  std::stringstream errorstream;
  errorstream << conf.loader(config.path());
  return errorstream.str();
}
} // end anonymous namespace

TEST_CASE("YamlSNIConfig accepts an ip_allow list")
{
  std::string value{
    GENERATE("192.168.1.0/24,10.0.0.1", "10.0.0.1-10.0.0.9", "2001:db8::/32", "\"192.168.1.0/24 , 10.0.0.0/8 \"", "\"\"")};

  CAPTURE(value);
  CHECK(load_ip_allow(value).empty());
}

TEST_CASE("YamlSNIConfig accepts an ip_allow file")
{
  std::string       content{GENERATE("192.168.1.0/24\n10.0.0.1\n", "192.168.1.0/24,10.0.0.1", "192.168.1.0/24\r\n10.0.0.0/8\r\n",
                                     "\n 192.168.1.0/24 \n\n10.0.0.1")};
  AddressFile const file{content};

  CAPTURE(content);
  CHECK(load_ip_allow(std::string{"\"@"}.append(file.path()).append("\"")).empty());
}

TEST_CASE("YamlSNIConfig rejects an ip_allow list with an entry that is not an address")
{
  auto [value, entry] = GENERATE(table<std::string, std::string>({
    {"office",                    "office"                   },
    {"192.168.1.0/33",            "192.168.1.0/33"           },
    {"192.168.1.0/24,10.0.0.256", "10.0.0.256"               },
    {"192.168.1.0/24;10.0.0.0/8", "192.168.1.0/24;10.0.0.0/8"},
    {"",                          "null"                     },
  }));

  CAPTURE(value);
  CHECK(load_ip_allow(value).find("\"ip_allow\": \"" + entry + "\" is not an IP address, network, or range") != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects an ip_allow file that cannot be used")
{
  auto [content, error] = GENERATE(table<std::string, std::string>({
    {"# office\n192.168.1.0/24\n", "\"# office\" is not an IP address, network, or range"},
    {"",                           "no IP addresses in"                                  },
    {"\n",                         "no IP addresses in"                                  },
  }));
  AddressFile const file{content};

  CAPTURE(content);
  CHECK(load_ip_allow(std::string{"\"@"}.append(file.path()).append("\"")).find(error) != std::string::npos);
}

TEST_CASE("YamlSNIConfig rejects an ip_allow file that cannot be read")
{
  CHECK(load_ip_allow("\"@\"").find("unable to load file") != std::string::npos);
  CHECK(load_ip_allow("\"@/nonexistent/addresses.txt\"").find("unable to load file /nonexistent/addresses.txt") !=
        std::string::npos);
}
