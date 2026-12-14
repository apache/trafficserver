/** @file
 *
 *  Selection between legacy-format configuration files and their YAML replacements.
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

#include "records/LegacyConfigFiles.h"

#include <array>
#include <vector>

#include "records/RecCore.h"
#include "swoc/TextView.h"
#include "swoc/swoc_file.h"
#include "tscore/Diags.h"
#include "tscore/Filenames.h"
#include "tscore/ink_assert.h"

namespace
{
/// A configuration file that moved from a legacy format to YAML.
struct LegacyConfigFile {
  /// Name of the legacy-format file in the configuration directory.
  std::string_view legacy_name;

  /// Name of the YAML file that replaces it.
  std::string_view replacement;

  /// Record that names the file to read, or empty if the name is fixed.
  std::string_view filename_record = {};

  /// Record that names the legacy file, for a file whose legacy name was configurable,
  /// or empty if the legacy file is always @c legacy_name.
  std::string_view legacy_filename_record = {};

  /// Extension that marks a filename_record value as a legacy-format file.
  std::string_view legacy_extension = {};

  /// traffic_ctl command, run from the configuration directory, that converts the legacy file.
  std::string_view convert_command;

  /// Whether the legacy file is read only alongside another row's legacy file for
  /// the same replacement. Such a row is never resolved to and gets no warning of its
  /// own, but it still conflicts with the YAML file.
  bool is_companion = false;
};

constexpr std::array LEGACY_CONFIG_FILES{
  LegacyConfigFile{
                   .legacy_name      = "ssl_multicert.config",
                   .replacement      = ts::filename::SSL_MULTICERT,
                   .filename_record  = "proxy.config.ssl.server.multicert.filename",
                   .legacy_extension = ".config",
                   .convert_command  = "traffic_ctl config convert ssl_multicert ssl_multicert.config ssl_multicert.yaml",
                   },
  // storage.config holds the spans and volume.config the volumes; the storage loader
  // reads volume.config when it reads storage.config.
  LegacyConfigFile{
                   .legacy_name     = "storage.config",
                   .replacement     = ts::filename::STORAGE,
                   .convert_command = "traffic_ctl config convert storage storage.config volume.config storage.yaml",
                   },
  LegacyConfigFile{
                   .legacy_name     = "volume.config",
                   .replacement     = ts::filename::STORAGE,
                   .convert_command = "traffic_ctl config convert storage storage.config volume.config storage.yaml",
                   .is_companion    = true,
                   },
};

/// Which of a legacy file and its YAML replacement to read.
struct Choice {
  std::string path;                 ///< The file to read.
  std::string yaml_path;            ///< The YAML file that would be read if no legacy file were present.
  bool        is_legacy    = false; ///< Whether @c path is in the legacy format.
  bool        is_ambiguous = false; ///< Whether the legacy file and the YAML file both exist.
};

/// Path of @a entry's legacy file, from its legacy filename record if it has one.
std::string
legacy_path_of(LegacyConfigFile const &entry)
{
  if (entry.legacy_filename_record.empty()) {
    return RecConfigReadConfigPath(nullptr, std::string{entry.legacy_name}.c_str());
  }
  return RecConfigReadConfigPath(std::string{entry.legacy_filename_record}.c_str(), std::string{entry.legacy_name}.c_str());
}

Choice
choose(LegacyConfigFile const &entry)
{
  Choice choice;

  if (entry.filename_record.empty()) {
    choice.yaml_path = RecConfigReadConfigPath(nullptr, std::string{entry.replacement}.c_str());
  } else {
    choice.yaml_path = RecConfigReadConfigPath(std::string{entry.filename_record}.c_str());
    // An operator who names a legacy-format file has said which file to read.
    if (swoc::TextView{choice.yaml_path}.ends_with(entry.legacy_extension)) {
      choice.path      = choice.yaml_path;
      choice.is_legacy = true;
      return choice;
    }
  }

  std::string legacy_path   = legacy_path_of(entry);
  bool const  legacy_exists = swoc::file::exists(swoc::file::path{legacy_path});

  choice.is_ambiguous = legacy_exists && swoc::file::exists(swoc::file::path{choice.yaml_path});
  if (legacy_exists && !choice.is_ambiguous) {
    choice.path      = std::move(legacy_path);
    choice.is_legacy = true;
  } else {
    choice.path = choice.yaml_path;
  }
  return choice;
}

LegacyConfigFile const *
find_entry(std::string_view replacement)
{
  for (auto const &entry : LEGACY_CONFIG_FILES) {
    if (entry.replacement == replacement && !entry.is_companion) {
      return &entry;
    }
  }
  return nullptr;
}
} // namespace

std::string
resolve_legacy_config_path(std::string_view replacement)
{
  auto const *entry = find_entry(replacement);

  ink_release_assert(entry != nullptr);
  return choose(*entry).path;
}

void
check_legacy_config_files()
{
  std::string const        config_dir = RecConfigReadConfigDir();
  std::vector<std::string> conflicts;

  for (auto const &entry : LEGACY_CONFIG_FILES) {
    Choice const choice = choose(entry);

    if (choice.is_ambiguous) {
      std::string const legacy_path = legacy_path_of(entry);

      conflicts.emplace_back(legacy_path);
      conflicts.back()
        .append(" and ")
        .append(choice.yaml_path)
        .append(" both exist. If ")
        .append(entry.legacy_name)
        .append(" holds the configuration to use, convert it from ")
        .append(config_dir)
        .append(" with '")
        .append(entry.convert_command)
        .append("'. Then remove ")
        .append(entry.legacy_name)
        .append(".");
    } else if (choice.is_legacy && !entry.is_companion) {
      Warning("%s is in a deprecated format. ATS reads it in place of %s for now, but a future release will not. Convert it "
              "from %s with '%s'.",
              choice.path.c_str(), std::string{entry.replacement}.c_str(), config_dir.c_str(),
              std::string{entry.convert_command}.c_str());
    }
  }

  if (conflicts.empty()) {
    return;
  }

  // Emergency is the one message printed to the console at this point in startup,
  // so it carries every file pair and convert command rather than pointing at diags.log.
  std::string message = "Refusing to start: found " + std::to_string(conflicts.size()) +
                        " configuration file(s) in both a legacy format and YAML, so the one to read is ambiguous.";
  for (auto const &conflict : conflicts) {
    message.append(" ").append(conflict);
  }
  Emergency("%s", message.c_str());
}
