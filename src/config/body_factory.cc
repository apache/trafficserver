/** @file

  Body factory metadata configuration parsing implementation.

  @par License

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

#include "config/body_factory.h"

#include <cerrno>
#include <exception>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include <yaml-cpp/eventhandler.h>
#include <yaml-cpp/yaml.h>

#include "swoc/swoc_file.h"
#include "tsutil/ts_errata.h"

namespace
{

constexpr char KEY_BODY_FACTORY[]     = "body_factory";
constexpr char KEY_CONTENT_LANGUAGE[] = "content_language";
constexpr char KEY_CONTENT_CHARSET[]  = "content_charset";
constexpr char KEY_CONTENT_TYPE[]     = "content_type";

class EmptyYamlHandler final : public YAML::EventHandler
{
public:
  void
  OnDocumentStart(YAML::Mark const &) override
  {
  }
  void
  OnDocumentEnd() override
  {
  }
  void
  OnNull(YAML::Mark const &, YAML::anchor_t) override
  {
  }
  void
  OnAlias(YAML::Mark const &, YAML::anchor_t) override
  {
  }
  void
  OnScalar(YAML::Mark const &, std::string const &, YAML::anchor_t, std::string const &) override
  {
  }
  void
  OnSequenceStart(YAML::Mark const &, std::string const &, YAML::anchor_t, YAML::EmitterStyle::value) override
  {
  }
  void
  OnSequenceEnd() override
  {
  }
  void
  OnMapStart(YAML::Mark const &, std::string const &, YAML::anchor_t, YAML::EmitterStyle::value) override
  {
  }
  void
  OnMapEnd() override
  {
  }
};

bool
is_valid_header_value(std::string_view value)
{
  auto const is_ows = [](unsigned char c) { return c == ' ' || c == '\t'; };
  if (value.empty() || is_ows(value.front()) || is_ows(value.back())) {
    return false;
  }
  for (unsigned char const c : value) {
    // Reject NUL, CR, LF, and other ASCII control characters (including DEL), while allowing internal HTAB.
    if ((c < 0x20 && c != '\t') || c == 0x7f) {
      return false;
    }
  }
  return true;
}

} // namespace

namespace config
{

ConfigResult<BodyFactoryConfig>
BodyFactoryParser::parse(std::string const &filename)
{
  std::error_code ec;
  std::string     content = swoc::file::load(filename, ec);
  if (ec) {
    ConfigResult<BodyFactoryConfig> result;
    if (ec.value() == ENOENT) {
      result.file_not_found = true;
      result.errata.note(ERRATA_WARN, "Cannot open body factory configuration \"{}\" - {}", filename, ec);
    } else {
      result.errata.note(ERRATA_ERROR, "Failed to read body factory configuration from \"{}\" - {}", filename, ec);
    }
    return result;
  }

  return parse_yaml(content, filename);
}

ConfigResult<BodyFactoryConfig>
BodyFactoryParser::parse_yaml(std::string_view content, std::string_view filename)
{
  BodyFactoryConfig result;
  swoc::Errata      errata;
  std::string_view  fname = filename.empty() ? std::string_view{"body_factory.yaml"} : filename;

  if (content.empty()) {
    return {std::move(result), std::move(errata)};
  }

  try {
    std::string        buf{content};
    std::istringstream stream(buf);
    YAML::Parser       parser(stream);
    EmptyYamlHandler   handler;
    if (!parser.HandleNextDocument(handler)) {
      return {std::move(result), std::move(errata)};
    }
    if (parser.HandleNextDocument(handler)) {
      errata.note(ERRATA_ERROR, "Multiple YAML documents are not allowed in \"{}\"", fname);
      return {std::move(result), std::move(errata)};
    }

    YAML::Node const root = YAML::Load(buf);
    if (!root.IsMap()) {
      errata.note(ERRATA_ERROR, "Expected top-level map in \"{}\"", fname);
      return {std::move(result), std::move(errata)};
    }

    YAML::Node bf;
    bool       seen_bf = false;
    for (auto const &top : root) {
      if (!top.first.IsScalar()) {
        errata.note(ERRATA_ERROR, "Expected scalar top-level key in \"{}\"", fname);
        return {std::move(result), std::move(errata)};
      }
      if (std::string const key = top.first.as<std::string>(); key != KEY_BODY_FACTORY) {
        errata.note(ERRATA_DIAG, "Ignoring unknown key '{}' in \"{}\"", key, fname);
      } else if (seen_bf) {
        errata.note(ERRATA_ERROR, "Duplicate '{}' key in \"{}\"", KEY_BODY_FACTORY, fname);
        return {std::move(result), std::move(errata)};
      } else {
        seen_bf = true;
        bf.reset(top.second);
      }
    }

    if (!seen_bf) {
      errata.note(ERRATA_ERROR, "Missing '{}' key in \"{}\"", KEY_BODY_FACTORY, fname);
      return {std::move(result), std::move(errata)};
    }

    if (bf.IsNull()) {
      return {std::move(result), std::move(errata)};
    }

    if (!bf.IsMap()) {
      errata.note(ERRATA_ERROR, "Expected '{}' to be a map in \"{}\"", KEY_BODY_FACTORY, fname);
      return {std::move(result), std::move(errata)};
    }

    bool seen_language = false;
    bool seen_charset  = false;
    bool seen_type     = false;
    for (auto const &field : bf) {
      if (!field.first.IsScalar()) {
        errata.note(ERRATA_ERROR, "Expected scalar key under '{}' in \"{}\"", KEY_BODY_FACTORY, fname);
        return {std::move(result), std::move(errata)};
      }

      std::string const           key    = field.first.as<std::string>();
      std::optional<std::string> *target = nullptr;
      bool                       *seen   = nullptr;
      if (key == KEY_CONTENT_LANGUAGE) {
        target = &result.content_language;
        seen   = &seen_language;
      } else if (key == KEY_CONTENT_CHARSET) {
        target = &result.content_charset;
        seen   = &seen_charset;
      } else if (key == KEY_CONTENT_TYPE) {
        target = &result.content_type;
        seen   = &seen_type;
      } else {
        errata.note(ERRATA_DIAG, "Ignoring unknown body_factory key '{}' in \"{}\"", key, fname);
        continue;
      }

      if (*seen) {
        errata.note(ERRATA_ERROR, "Duplicate '{}' key in \"{}\"", key, fname);
        return {std::move(result), std::move(errata)};
      }
      *seen = true;

      YAML::Node const &val = field.second;
      if (val.IsNull()) {
        continue; // Key with no value counts as unset.
      }
      if (!val.IsScalar()) {
        errata.note(ERRATA_ERROR, "Expected scalar value for '{}' in \"{}\"", key, fname);
        return {std::move(result), std::move(errata)};
      }
      if (std::string value = val.as<std::string>(); !value.empty()) {
        if (!is_valid_header_value(value)) {
          errata.note(ERRATA_ERROR, "Invalid HTTP header value for '{}' in \"{}\"", key, fname);
          return {std::move(result), std::move(errata)};
        }
        *target = std::move(value);
      }
    }
  } catch (std::exception const &ex) {
    errata.note(ERRATA_ERROR, "YAML parse error in \"{}\": {}", fname, ex.what());
  }

  return {std::move(result), std::move(errata)};
}

} // namespace config
