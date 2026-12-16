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

  /// The @c traffic_ctl @c config @c convert subcommand that converts the legacy file.
  std::string_view convert_type;

  /// Legacy file the converter reads alongside this one, between it and the YAML file
  /// on the convert command line, or empty if the converter reads this file alone.
  std::string_view companion_name = {};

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
                   .convert_type     = "ssl_multicert",
                   },
  // storage.config holds the spans and volume.config the volumes; the storage loader
  // reads volume.config when it reads storage.config.
  LegacyConfigFile{
                   .legacy_name    = "storage.config",
                   .replacement    = ts::filename::STORAGE,
                   .convert_type   = "storage",
                   .companion_name = "volume.config",
                   },
  LegacyConfigFile{
                   .legacy_name  = "volume.config",
                   .replacement  = ts::filename::STORAGE,
                   .convert_type = "storage",
                   .is_companion = true,
                   },
};

/// Which of a legacy file and its YAML replacement to read.
struct Choice {
  std::string path;                 ///< The file to read.
  std::string yaml_path;            ///< The YAML file that would be read if no legacy file were present.
  bool        is_legacy    = false; ///< Whether @c path is in the legacy format.
  bool        is_ambiguous = false; ///< Whether the legacy file and the YAML file both exist.
  bool        is_named     = false; ///< Whether the filename record names @c path, a legacy-format file.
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
      choice.is_named  = true;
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

/// The row @ref resolve_legacy_config_path resolves @a replacement through.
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
/// @a text quoted so a POSIX shell reads it as one word.
std::string
shell_quote(std::string_view text)
{
  std::string quoted{"'"};

  for (char const c : text) {
    if (c == '\'') {
      quoted.append("'\\''");
    } else {
      quoted.push_back(c);
    }
  }
  quoted.push_back('\'');
  return quoted;
}

/// The traffic_ctl command that converts @a legacy_path of @a entry into @a yaml_path.
/// A companion row converts through the row it is read with, so the command names
/// that row's file first.
std::string
convert_command(LegacyConfigFile const &entry, std::string_view legacy_path, std::string_view yaml_path)
{
  if (entry.is_companion) {
    auto const *primary = find_entry(entry.replacement);

    ink_release_assert(primary != nullptr);
    return convert_command(*primary, legacy_path_of(*primary), yaml_path);
  }

  std::string command{"traffic_ctl config convert "};

  command.append(entry.convert_type).append(" ").append(shell_quote(legacy_path));
  if (!entry.companion_name.empty()) {
    command.append(" ").append(shell_quote(RecConfigReadConfigPath(nullptr, std::string{entry.companion_name}.c_str())));
  }
  command.append(" ").append(shell_quote(yaml_path));
  return command;
}

/// What the operator must do to settle the deprecated file of @a choice: the convert
/// command, and for a file the filename record names, the record change that follows.
std::string
deprecation_advice(LegacyConfigFile const &entry, Choice const &choice)
{
  if (!choice.is_named) {
    return "Convert it with: " + convert_command(entry, choice.path, choice.yaml_path) + ".";
  }

  // The record names the legacy file, so the converted file needs a name of its own.
  swoc::TextView    stem{choice.path};
  std::string const yaml_path = std::string{stem.remove_suffix(entry.legacy_extension.size())} + ".yaml";

  return "Convert it with: " + convert_command(entry, choice.path, yaml_path) + ", then set " + std::string{entry.filename_record} +
         " to " + yaml_path + ".";
}

/// Why @a choice of @a entry cannot be resolved, and how to resolve it.
std::string
conflict_description(LegacyConfigFile const &entry, Choice const &choice)
{
  std::string const legacy_path = legacy_path_of(entry);

  return legacy_path + " and " + choice.yaml_path + " both exist. If " + legacy_path +
         " holds the configuration to use, convert it with: " + convert_command(entry, legacy_path, choice.yaml_path) +
         ". Then remove " + legacy_path + ".";
}

} // namespace

std::string
resolve_legacy_config_path(std::string_view replacement)
{
  auto const *entry = find_entry(replacement);

  ink_release_assert(entry != nullptr);
  return choose(*entry).path;
}

std::string
legacy_config_conflict(std::string_view replacement)
{
  ink_release_assert(find_entry(replacement) != nullptr);

  // Companion rows count too: a volume.config beside storage.yaml is as ambiguous as a
  // storage.config there.
  std::string conflicts;

  for (auto const &entry : LEGACY_CONFIG_FILES) {
    if (entry.replacement != replacement) {
      continue;
    }
    if (Choice const choice = choose(entry); choice.is_ambiguous) {
      conflicts.append(conflicts.empty() ? "" : " ").append(conflict_description(entry, choice));
    }
  }
  return conflicts;
}

std::string_view
legacy_config_name(std::string_view replacement)
{
  auto const *entry = find_entry(replacement);

  ink_release_assert(entry != nullptr);
  return entry->legacy_name;
}

void
check_legacy_config_files()
{
  std::vector<std::string> conflicts;

  for (auto const &entry : LEGACY_CONFIG_FILES) {
    Choice const choice = choose(entry);

    if (choice.is_ambiguous) {
      conflicts.emplace_back(conflict_description(entry, choice));
    } else if (choice.is_legacy && !entry.is_companion) {
      Warning("%s is in a deprecated format. ATS reads it in place of %s for now, but a future release will not. %s",
              choice.path.c_str(), std::string{entry.replacement}.c_str(), deprecation_advice(entry, choice).c_str());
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
