/** @file
 *
 *  Startup check for configuration files that ATS 11 no longer reads.
 *
 *
 *  @par License
 *
 *  Licensed to the Apache Software Foundation (ASF) under one
 *  or more contributor license agreements.  See the NOTICE file
 *  distributed with this work for additional information
 *  regarding copyright ownership.  The ASF licenses this file
 *  to you under the Apache License, Version 2.0 (the
 *  "License"); you may not use this file except in compliance
 *  with the License.  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#include "LegacyConfigFiles.h"

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "records/RecCore.h"
#include "swoc/TextView.h"
#include "swoc/swoc_file.h"
#include "tscore/Diags.h"
#include "tscore/Filenames.h"

namespace
{
/// A configuration file whose old format traffic_server no longer reads.
struct LegacyConfigFile {
  /// Name of the old file in the configuration directory.
  std::string_view legacy_name;

  /// Name of the file that replaces it.
  std::string_view replacement;

  /// Record that names the replacement file, or empty if the name is fixed. A
  /// record that still names a legacy-format file is refused too.
  std::string_view filename_record = {};

  /// The legacy file extension a filename_record value is refused for.
  std::string_view legacy_extension = {};

  /// traffic_ctl command, run from the configuration directory, that converts the old file.
  std::string_view convert_command;

  /// Extra advice for when the convert command does not fit, or empty.
  std::string_view hint = {};
};

constexpr std::array LEGACY_CONFIG_FILES{
  LegacyConfigFile{
                   .legacy_name      = "ssl_multicert.config",
                   .replacement      = ts::filename::SSL_MULTICERT,
                   .filename_record  = "proxy.config.ssl.server.multicert.filename",
                   .legacy_extension = ".config",
                   .convert_command  = "traffic_ctl config convert ssl_multicert ssl_multicert.config ssl_multicert.yaml",
                   },
  // The storage converter reads both files and accepts a missing volume.config.
  LegacyConfigFile{
                   .legacy_name     = "storage.config",
                   .replacement     = ts::filename::STORAGE,
                   .convert_command = "traffic_ctl config convert storage storage.config volume.config storage.yaml",
                   },
  LegacyConfigFile{
                   .legacy_name     = "volume.config",
                   .replacement     = ts::filename::STORAGE,
                   .convert_command = "traffic_ctl config convert storage storage.config volume.config storage.yaml",
                   .hint            = "If storage.config is already converted, add these volumes to storage.yaml by hand.",
                   },
};

/**
 * Describe each way @a entry's legacy format is in use.
 *
 * @param[in] entry The legacy file to look for.
 * @param[in] config_dir The configuration directory the convert command runs from.
 * @param[in,out] problems Gets one sentence per use found: the legacy file in the
 *   configuration directory, or a filename record naming a legacy-format file.
 */
void
find_legacy_use(LegacyConfigFile const &entry, std::string const &config_dir, std::vector<std::string> &problems)
{
  std::string const legacy_path = RecConfigReadConfigPath(nullptr, std::string{entry.legacy_name}.c_str());
  if (swoc::file::exists(swoc::file::path{legacy_path})) {
    problems.emplace_back(legacy_path);
    problems.back()
      .append(" is no longer read; ATS reads only ")
      .append(entry.replacement)
      .append(". Convert it from ")
      .append(config_dir)
      .append(" with '")
      .append(entry.convert_command)
      .append("', then remove ")
      .append(entry.legacy_name)
      .append(".");
    if (!entry.hint.empty()) {
      problems.back().append(" ").append(entry.hint);
    }
  }

  if (!entry.filename_record.empty()) {
    std::string const record{entry.filename_record};
    std::string const configured = RecConfigReadConfigPath(record.c_str());
    if (swoc::TextView{configured}.ends_with(entry.legacy_extension)) {
      problems.emplace_back(record);
      problems.back()
        .append(" names ")
        .append(configured)
        .append(", a legacy-format file that is no longer read; convert it with '")
        .append(entry.convert_command)
        .append("' and set ")
        .append(record)
        .append(" to the YAML file.");
    }
  }
}
} // namespace

void
check_legacy_config_files()
{
  std::string const        config_dir = RecConfigReadConfigDir();
  std::vector<std::string> problems;

  for (auto const &entry : LEGACY_CONFIG_FILES) {
    find_legacy_use(entry, config_dir, problems);
  }

  if (problems.empty()) {
    return;
  }

  // Emergency is the one message printed to the console at this point in startup,
  // so it carries every file and convert command rather than pointing at diags.log.
  std::string message = "Refusing to start so the server does not run on default configuration: found " +
                        std::to_string(problems.size()) + " legacy configuration file(s) that ATS no longer reads.";
  for (auto const &problem : problems) {
    message.append(" ").append(problem);
  }
  Emergency("%s", message.c_str());
}
