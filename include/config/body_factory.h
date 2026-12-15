/** @file

  Body factory metadata configuration parsing.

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

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "config/config_result.h"

namespace config
{

/**
 * Metadata for a body factory template set parsed from body_factory.yaml.
 */
struct BodyFactoryConfig {
  std::optional<std::string> content_language; ///< Value for Content-Language (empty/null means unset).
  std::optional<std::string> content_charset;  ///< Value for Content-Charset (empty/null means unset).
  std::optional<std::string> content_type;     ///< Value for Content-Type (empty/null means unset).
};

/**
 * Parser for body_factory.yaml configuration files.
 */
class BodyFactoryParser
{
public:
  /**
   * Parse a body_factory.yaml file from disk.
   *
   * @param[in] filename Path to the YAML configuration file.
   * @return ConfigResult containing parsed metadata or diagnostics.
   */
  ConfigResult<BodyFactoryConfig> parse(std::string const &filename);

  /**
   * Parse body_factory.yaml content from memory.
   *
   * @param[in] content YAML content to parse.
   * @param[in] filename File name used in warning and error messages.
   * @return ConfigResult containing parsed metadata or diagnostics.
   */
  ConfigResult<BodyFactoryConfig> parse_yaml(std::string_view content, std::string_view filename = {});
  /**
   * Parse a legacy .body_factory_info file from disk.
   *
   * @param[in] filename Path to the legacy .body_factory_info file.
   * @return ConfigResult containing parsed metadata or diagnostics.
   */
  ConfigResult<BodyFactoryConfig> parse_legacy(std::string const &filename);

  /**
   * Parse legacy .body_factory_info content from memory.
   *
   * @param[in] content Legacy .body_factory_info content to parse.
   * @param[in] filename File name used in warning and error messages.
   * @return ConfigResult containing parsed metadata or diagnostics.
   */
  ConfigResult<BodyFactoryConfig> parse_legacy_content(std::string_view content, std::string_view filename = {});
};

/**
 * Marshaller for emitting body_factory.yaml configuration.
 */
class BodyFactoryMarshaller
{
public:
  /**
   * Serialize a BodyFactoryConfig into YAML format.
   *
   * @param[in] config Parsed body factory configuration.
   * @return YAML representation under the top-level body_factory key.
   */
  std::string to_yaml(BodyFactoryConfig const &config) const;
};

} // namespace config
