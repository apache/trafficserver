/** @file

  Plugin init declarations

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

#include <string>
#include <sys/types.h>
#include <vector>
#include "config/config_result.h"
#include "tscore/List.h"
#include "tscore/ink_memory.h"

enum class PluginDynamicReloadMode { OFF, ON, COUNT };

// read records.yaml to parse plugin related configs
void parsePluginConfig();

bool isPluginDynamicReloadEnabled();

struct PluginYAMLEntry {
  std::string              path;
  bool                     enabled{true};
  int                      load_order{-1};
  std::vector<std::string> params;
  std::string              config_literal;
};

using PluginYAMLEntries = std::vector<PluginYAMLEntry>;

struct PluginLoadSummary {
  struct Entry {
    std::string path;
    int         load_order{-1};
    bool        enabled{true};
    bool        loaded{false};
    int         index{0};
  };
  std::string        source;
  std::vector<Entry> entries;
};

const PluginLoadSummary &get_plugin_load_summary();

struct PluginRegInfo {
  PluginRegInfo();
  ~PluginRegInfo();

  bool  plugin_registered = false;
  char *plugin_path       = nullptr;

  char *plugin_name   = nullptr;
  char *vendor_name   = nullptr;
  char *support_email = nullptr;

  void *dlh = nullptr;

  LINK(PluginRegInfo, link);
};

// Plugin registration vars
extern DLL<PluginRegInfo> plugin_reg_list;
extern PluginRegInfo     *plugin_reg_current;

bool plugin_init(bool validateOnly = false);
bool plugin_yaml_init(bool validateOnly = false);
bool plugin_dso_load(const char *path, void *&handle, void *&init, std::string &error);

/// Parse plugin.yaml and return sorted entries.
/// Exposed (non-static) for unit testing.
config::ConfigResult<PluginYAMLEntries> parse_plugin_yaml(const char *yaml_path);

/// Writes inline config files to the config directory. A plugin that resolves
/// a relative path from the directory of its config file, such as
/// header_rewrite's set-body-from-file, then finds the same files at startup
/// and in a config check. Startup names each file `.<stem>_inline_<n>.conf`. A
/// check gives each one a unique name and removes it with this object, so it
/// does not replace the files a running traffic_server's plugins were started
/// with: a plugin that rereads its file on a configuration reload would
/// otherwise pick up text that was only meant to be checked.
///
/// verify_config runs without the server's process lock, so a traffic_server
/// can start, and run cleanup_inline_configs(), while a check is loading
/// plugins. A check therefore holds an exclusive flock() on each of its files
/// until it removes them, and cleanup_inline_configs() leaves a locked file
/// alone. On a file system without locks the check warns, and its files are
/// unprotected. The lock is flock(), not fcntl(), because a plugin that opens
/// and closes the file in the same process would release an fcntl() lock.
///
/// Only the user that runs a check, and root, can read its files: they have
/// startup's mode for the same text without its group and other bits. A
/// plugin's Fatal() normally removes the check's files before the process
/// exits; it cannot when Diags was not set up before the first check, or while
/// another thread holds the list of checks, as when it is listing a check's
/// file or is in its own Fatal(). A check that ends any other way leaves them
/// behind; the lock ends once the check's process, and any child still holding
/// its descriptors, exits, and the next startup removes them if it runs as the
/// check's user or as root.
///
/// Exposed for unit testing.
class InlineConfigFiles
{
public:
  /// @a config_dir is where the files go. @a is_check selects the unique,
  /// locked files of a config check, removed when this object is.
  InlineConfigFiles(std::string config_dir, bool is_check);
  // The list of checks holds this object's address, so it cannot be copied or moved.
  InlineConfigFiles(const InlineConfigFiles &)            = delete;
  InlineConfigFiles &operator=(const InlineConfigFiles &) = delete;
  InlineConfigFiles(InlineConfigFiles &&)                 = delete;
  InlineConfigFiles &operator=(InlineConfigFiles &&)      = delete;
  ~InlineConfigFiles();

  /// Write @a entry's inline config as file number @a index, the `<n>` in its
  /// name. Returns the file's path, or the reason it could not be written.
  config::ConfigResult<std::string> write(const PluginYAMLEntry &entry, int index);

private:
  struct CheckFile {
    std::string   path;
    ats_scoped_fd fd; ///< Holds the file's flock() until the file is removed.
  };

  /// Diags cleanup function that removes the files of this process's checks.
  static void remove_live_check_files();

  std::string            _config_dir;  ///< Where the files are written.
  bool                   _is_check;    ///< True for a config check, which writes files of its own.
  pid_t                  _owner;       ///< The process that made this object.
  std::vector<CheckFile> _check_files; ///< The files a config check made, removed with this object.
};

/// Remove the inline config files in @a config_dir that an earlier
/// traffic_server or an ended config check left behind. A config check's file
/// that is still locked, or that this process cannot open or lock, stays. A
/// link to a regular file is removed, whatever its name, and any other entry
/// that is not a regular file is skipped. Exposed for unit testing.
void cleanup_inline_configs(const std::string &config_dir);

/** Abstract interface class for plugin based continuations.

    The primary intended use of this is for logging so that continuations
    that generate logging messages can generate plugin local data in a
    generic way.

    The core will at appropriate times dynamically cast the continuation
    to this class and if successful access the plugin data via these
    methods.

    Plugins should mix this in to continuations for which it is useful.
    The default implementations return empty / invalid responses and should
    be overridden by the plugin.
 */
class PluginIdentity
{
public:
  /// Make sure destructor is virtual.
  virtual ~PluginIdentity() {}
  /** Get the plugin tag.
      The returned string must have a lifetime at least as long as the plugin.
      @return A string identifying the plugin or @c NULL.
  */
  virtual char const *
  getPluginTag() const
  {
    return nullptr;
  }
  /** Get the plugin instance ID.
      A plugin can create multiple subsidiary instances. This is used as the
      identifier for those to distinguish the instances.
  */
  virtual int64_t
  getPluginId() const
  {
    return 0;
  }
};

void enablePluginDynamicReload();
void disablePluginDynamicReload();
