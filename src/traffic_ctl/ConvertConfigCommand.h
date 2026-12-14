/** @file

  Configuration format conversion command for traffic_ctl.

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

#include "CtrlCommands.h"

/**
 * Command handler for configuration format conversion.
 *
 * Converts configuration files from legacy formats to YAML.
 * Supports: ssl_multicert, storage, plugin_config, body_factory
 */
class ConvertConfigCommand : public CtrlCommand
{
public:
  /**
   * Construct the command from parsed arguments.
   *
   * @param[in] args Parsed command line arguments.
   */
  ConvertConfigCommand(ts::Arguments *args);

private:
  void convert_ssl_multicert();
  void convert_storage();
  void convert_plugin_config();
  void convert_body_factory();

  std::string _input_file;
  std::string _output_file;

  // For storage conversion only: optional volume.config path.
  std::string _volume_config_file;

  // For plugin_config conversion: drop disabled entries from output.
  bool _skip_disabled{false};
};
