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
#include <string>
#include <string_view>

#include <yaml-cpp/yaml.h>

#include "swoc/swoc_file.h"
#include "tsutil/ts_diag_levels.h"

namespace
{

constexpr swoc::Errata::Severity ERRATA_NOTE_SEV{static_cast<swoc::Errata::severity_type>(DL_Note)};
constexpr swoc::Errata::Severity ERRATA_WARN_SEV{static_cast<swoc::Errata::severity_type>(DL_Warning)};
constexpr swoc::Errata::Severity ERRATA_ERROR_SEV{static_cast<swoc::Errata::severity_type>(DL_Error)};

constexpr char KEY_BODY_FACTORY[]     = "body_factory";
constexpr char KEY_CONTENT_LANGUAGE[] = "content_language";
constexpr char KEY_CONTENT_CHARSET[]  = "content_charset";
constexpr char KEY_CONTENT_TYPE[]     = "content_type";

std::string_view
display_name(std::string_view filename)
{
  return filename.empty() ? std::string_view{"body_factory.yaml"} : filename;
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
      result.errata.note(ERRATA_WARN_SEV, "Cannot open body factory configuration \"{}\" - {}", filename, ec);
    } else {
      result.errata.note(ERRATA_ERROR_SEV, "Failed to read body factory configuration from \"{}\" - {}", filename, ec);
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
  std::string_view  fname = display_name(filename);

  if (content.empty()) {
    return {std::move(result), std::move(errata)};
  }

  try {
    YAML::Node const root = YAML::Load(std::string{content});
    if (root.IsNull()) {
      return {std::move(result), std::move(errata)};
    }

    if (!root.IsMap()) {
      return {
        std::move(result),
        swoc::Errata(ERRATA_ERROR_SEV, "Expected top-level map in \"{}\"", fname),
      };
    }

    for (auto const &top : root) {
      if (!top.first.IsScalar()) {
        return {
          std::move(result),
          swoc::Errata(ERRATA_ERROR_SEV, "Expected scalar top-level key in \"{}\"", fname),
        };
      }
      if (std::string const key = top.first.as<std::string>(); key != KEY_BODY_FACTORY) {
        errata.note(ERRATA_NOTE_SEV, "Ignoring unknown key '{}' in \"{}\"", key, fname);
      }
    }

    YAML::Node const bf = root[KEY_BODY_FACTORY];
    if (!bf.IsDefined()) {
      return {
        std::move(result),
        swoc::Errata(ERRATA_ERROR_SEV, "Missing '{}' key in \"{}\"", KEY_BODY_FACTORY, fname),
      };
    }

    if (bf.IsNull()) {
      return {std::move(result), std::move(errata)};
    }

    if (!bf.IsMap()) {
      return {
        std::move(result),
        swoc::Errata(ERRATA_ERROR_SEV, "Expected '{}' to be a map in \"{}\"", KEY_BODY_FACTORY, fname),
      };
    }

    for (auto const &field : bf) {
      if (!field.first.IsScalar()) {
        return {
          std::move(result),
          swoc::Errata(ERRATA_ERROR_SEV, "Expected scalar key under '{}' in \"{}\"", KEY_BODY_FACTORY, fname),
        };
      }

      std::string const           key    = field.first.as<std::string>();
      std::optional<std::string> *target = nullptr;
      if (key == KEY_CONTENT_LANGUAGE) {
        target = &result.content_language;
      } else if (key == KEY_CONTENT_CHARSET) {
        target = &result.content_charset;
      } else if (key == KEY_CONTENT_TYPE) {
        target = &result.content_type;
      } else {
        errata.note(ERRATA_NOTE_SEV, "Ignoring unknown body_factory key '{}' in \"{}\"", key, fname);
        continue;
      }

      YAML::Node const &val = field.second;
      if (val.IsNull()) {
        continue; // Key with no value counts as unset.
      }
      if (!val.IsScalar()) {
        return {
          std::move(result),
          swoc::Errata(ERRATA_ERROR_SEV, "Expected scalar value for '{}' in \"{}\"", key, fname),
        };
      }
      if (std::string value = val.as<std::string>(); !value.empty()) {
        *target = std::move(value);
      }
    }
  } catch (std::exception const &ex) {
    return {
      std::move(result),
      swoc::Errata(ERRATA_ERROR_SEV, "YAML parse error in \"{}\": {}", fname, ex.what()),
    };
  }

  return {std::move(result), std::move(errata)};
}

} // namespace config
