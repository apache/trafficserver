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
  std::string_view filename_record;

  /// The legacy file extension a filename_record value is refused for.
  std::string_view legacy_extension;

  /// traffic_ctl command, run from the configuration directory, that converts the old file.
  std::string_view convert_command;
};

constexpr std::array LEGACY_CONFIG_FILES{
  LegacyConfigFile{
                   .legacy_name      = "ssl_multicert.config",
                   .replacement      = ts::filename::SSL_MULTICERT,
                   .filename_record  = "proxy.config.ssl.server.multicert.filename",
                   .legacy_extension = ".config",
                   .convert_command  = "traffic_ctl config convert ssl_multicert ssl_multicert.config ssl_multicert.yaml",
                   },
  LegacyConfigFile{
                   .legacy_name      = "cache.config",
                   .replacement      = ts::filename::CACHE,
                   .filename_record  = "proxy.config.cache.control.filename",
                   .legacy_extension = ".config",
                   .convert_command  = "traffic_ctl config convert cache cache.config cache.yaml",
                   },
};

/**
 * Report whether @a entry's legacy format is in use.
 *
 * @param[in] entry The legacy file to look for.
 * @param[in] config_dir The configuration directory, for the log message.
 * @return Whether a legacy file or a filename record naming one was found.
 */
bool
report_legacy_use(LegacyConfigFile const &entry, std::string const &config_dir)
{
  bool found = false;

  std::string const legacy_path = RecConfigReadConfigPath(nullptr, std::string{entry.legacy_name}.c_str());
  if (swoc::file::exists(swoc::file::path{legacy_path})) {
    Error("%s is no longer read; ATS reads only %s. Convert it from %s with '%.*s', then remove %.*s.", legacy_path.c_str(),
          std::string{entry.replacement}.c_str(), config_dir.c_str(), static_cast<int>(entry.convert_command.size()),
          entry.convert_command.data(), static_cast<int>(entry.legacy_name.size()), entry.legacy_name.data());
    found = true;
  }

  if (!entry.filename_record.empty()) {
    std::string const record{entry.filename_record};
    std::string const configured = RecConfigReadConfigPath(record.c_str());
    if (swoc::TextView{configured}.ends_with(entry.legacy_extension)) {
      Error("%s names %s, a legacy-format file that is no longer read; convert it with '%.*s' and set %s to the YAML file.",
            record.c_str(), configured.c_str(), static_cast<int>(entry.convert_command.size()), entry.convert_command.data(),
            record.c_str());
      found = true;
    }
  }

  return found;
}
} // namespace

void
check_legacy_config_files()
{
  std::string const config_dir = RecConfigReadConfigDir();
  int               found      = 0;

  for (auto const &entry : LEGACY_CONFIG_FILES) {
    if (report_legacy_use(entry, config_dir)) {
      ++found;
    }
  }

  if (found > 0) {
    Emergency("Found %d legacy configuration file(s) in %s that ATS no longer reads; convert them as logged above. Refusing to "
              "start so the server does not run on default configuration.",
              found, config_dir.c_str());
  }
}
