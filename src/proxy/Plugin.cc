/** @file

  Plugin init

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

#include <cstdio>
#include <sys/file.h>
#include <sys/stat.h>
#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "tscore/ink_platform.h"
#include "tscore/ink_file.h"
#include "tscore/ParseRules.h"
#include "records/RecCore.h"
#include "tscore/Layout.h"
#include "proxy/Plugin.h"
#include "proxy/http/remap/RemapPluginInfo.h"
#include "tscore/ink_cap.h"
#include "tscore/Filenames.h"
#include "tscore/Diags.h"
#include "tsutil/ts_errata.h"
#include <yaml-cpp/yaml.h>
#include <yaml-cpp/eventhandler.h>

#define MAX_PLUGIN_ARGS 64

static PluginDynamicReloadMode plugin_dynamic_reload_mode = PluginDynamicReloadMode::ON;

bool
isPluginDynamicReloadEnabled()
{
  return PluginDynamicReloadMode::ON == plugin_dynamic_reload_mode;
}

void
enablePluginDynamicReload()
{
  plugin_dynamic_reload_mode = PluginDynamicReloadMode::ON;
}

void
disablePluginDynamicReload()
{
  plugin_dynamic_reload_mode = PluginDynamicReloadMode::OFF;
}

void
parsePluginDynamicReloadConfig()
{
  int int_plugin_dynamic_reload_mode;

  int_plugin_dynamic_reload_mode = RecGetRecordInt("proxy.config.plugin.dynamic_reload_mode").value_or(0);
  plugin_dynamic_reload_mode     = static_cast<PluginDynamicReloadMode>(int_plugin_dynamic_reload_mode);

  if (static_cast<int>(plugin_dynamic_reload_mode) < 0 ||
      static_cast<int>(plugin_dynamic_reload_mode) >= static_cast<int>(PluginDynamicReloadMode::COUNT)) {
    Warning("proxy.config.plugin.dynamic_reload_mode out of range. using default value.");
    plugin_dynamic_reload_mode = PluginDynamicReloadMode::ON;
  }
  Note("Initialized plugin_dynamic_reload_mode: %d", static_cast<int>(plugin_dynamic_reload_mode));
}

void
parsePluginConfig()
{
  parsePluginDynamicReloadConfig();
}

static const char *plugin_dir = ".";

static void
plugin_dir_init()
{
  static bool once = true;

  if (once) {
    plugin_dir = ats_stringdup(RecConfigReadPluginDir());
    once       = false;
  }
}

using init_func_t = void (*)(int, char **);

namespace
{
/** Plugin context for global plugins, which load via raw dlopen() rather than the
 *  PluginFactory/PluginDso path and so would otherwise have no PluginThreadContext to carry their
 *  identity. Installed as the thread-local pluginThreadContext around TSPluginInit so the plugin's
 *  continuations are stamped with it. Global plugins are never unloaded, so acquire()/release() are
 *  no-ops and instances live for the process lifetime. */
class GlobalPluginContext : public PluginThreadContext
{
public:
  explicit GlobalPluginContext(std::string_view name) { registerPluginMetrics(name); }
  void
  acquire() override
  {
  }
  void
  release() override
  {
  }
};

// Keeps global-plugin contexts reachable for the process lifetime; mutated single-threaded at startup.
std::vector<GlobalPluginContext *> g_global_plugin_contexts;
} // namespace

static PluginLoadSummary s_plugin_load_summary;

const PluginLoadSummary &
get_plugin_load_summary()
{
  return s_plugin_load_summary;
}

// Plugin registration vars
//
//    plugin_reg_list has an entry for each plugin
//      we've successfully been able to load
//    plugin_reg_current is used to associate the
//      plugin we're in the process of loading with
//      it struct.  We need this global pointer since
//      the API doesn't have any plugin context.  Init
//      is single threaded so we can get away with the
//      global pointer
//
DLL<PluginRegInfo> plugin_reg_list;
PluginRegInfo     *plugin_reg_current = nullptr;

PluginRegInfo::PluginRegInfo() = default;

PluginRegInfo::~PluginRegInfo()
{
  // We don't support unloading plugins once they are successfully loaded, so assert
  // that we don't accidentally attempt this.
  ink_release_assert(this->plugin_registered == false);
  ink_release_assert(this->link.prev == nullptr);

  ats_free(this->plugin_path);
  ats_free(this->plugin_name);
  ats_free(this->vendor_name);
  ats_free(this->support_email);
  if (dlh) {
    dlclose(dlh);
  }
}

bool
plugin_dso_load(const char *path, void *&handle, void *&init, std::string &error)
{
  handle = dlopen(path, RTLD_NOW);
  init   = nullptr;
  if (!handle) {
    error.assign("unable to load '").append(path).append("': ").append(dlerror());
    Error("%s", error.c_str());
    return false;
  }

  init = dlsym(handle, "TSPluginInit");
  if (!init) {
    error.assign("unable to find TSPluginInit function in '").append(path).append("': ").append(dlerror());
    Error("%s", error.c_str());
    dlclose(handle);
    handle = nullptr;
    return false;
  }

  return true;
}

bool
single_plugin_init(int argc, char *argv[], bool validateOnly)
{
  char        path[PATH_NAME_MAX];
  init_func_t init;

  if (argc < 1) {
    return true;
  }
  ink_filepath_make(path, sizeof(path), plugin_dir, argv[0]);

  Note("loading plugin '%s'", path);

  for (PluginRegInfo *plugin_reg_temp = plugin_reg_list.head; plugin_reg_temp != nullptr;
       plugin_reg_temp                = (plugin_reg_temp->link).next) {
    if (strcmp(plugin_reg_temp->plugin_path, path) == 0) {
      Warning("multiple loading of plugin %s", path);
      break;
    }
  }

  // elevate the access to read files as root if compiled with capabilities, if not
  // change the effective user to root
  {
    uint32_t elevate_access = 0;
    elevate_access          = RecGetRecordInt("proxy.config.plugin.load_elevated").value_or(0);
    ElevateAccess access(elevate_access ? ElevateAccess::FILE_PRIVILEGE : 0);

    void       *handle, *initptr = nullptr;
    std::string error;
    bool        loaded = plugin_dso_load(path, handle, initptr, error);
    init               = reinterpret_cast<init_func_t>(initptr);

    if (!loaded) {
      if (validateOnly) {
        return false;
      }
      Fatal("%s", error.c_str());
      return false; // this line won't get called since Fatal brings down ATS
    }

    // Allocate a new registration structure for the
    //    plugin we're starting up
    ink_assert(plugin_reg_current == nullptr);
    plugin_reg_current              = new PluginRegInfo;
    plugin_reg_current->plugin_path = ats_strdup(path);
    plugin_reg_current->dlh         = handle;

#if (!defined(kfreebsd) && defined(freebsd)) || defined(darwin)
    optreset = 1;
#endif
#if defined(__GLIBC__)
    optind = 0;
#else
    optind = 1;
#endif
    opterr = 0;
    optarg = nullptr;

    // Install this plugin's context around TSPluginInit so the continuations it creates carry its
    // identity (see GlobalPluginContext).
    auto *global_context = new GlobalPluginContext(path);
    g_global_plugin_contexts.push_back(global_context);
    auto *prev_plugin_context = pluginThreadContext;
    pluginThreadContext       = global_context;

    init(argc, argv);

    pluginThreadContext = prev_plugin_context;
  } // done elevating access

  if (plugin_reg_current->plugin_registered) {
    plugin_reg_list.push(plugin_reg_current);
  } else {
    Fatal("plugin '%s' not registered by calling TSPluginRegister", path);
    return false; // this line won't get called since Fatal brings down ATS
  }

  plugin_reg_current = nullptr;
  Note("plugin '%s' finished loading", path);
  return true;
}

static char *
plugin_expand(char *arg, const char *source)
{
  RecDataT data_type;
  char    *str = nullptr;

  if (*arg != '$') {
    return nullptr;
  }
  // skip the $ character
  arg += 1;

  if (RecGetRecordDataType(arg, &data_type) != REC_ERR_OKAY) {
    goto not_found;
  }

  switch (data_type) {
  case RECD_STRING: {
    auto rec_str{RecGetRecordStringAlloc(arg)};
    if (!rec_str) {
      goto not_found;
    }
    return ats_stringdup(rec_str);
    break;
  }
  case RECD_FLOAT: {
    auto float_val{RecGetRecordFloat(arg)};
    if (!float_val) {
      goto not_found;
    }
    str = static_cast<char *>(ats_malloc(128));
    snprintf(str, 128, "%f", static_cast<float>(float_val.value()));
    return str;
    break;
  }
  case RECD_INT: {
    auto int_val{RecGetRecordInt(arg)};
    if (!int_val) {
      goto not_found;
    }
    str = static_cast<char *>(ats_malloc(128));
    snprintf(str, 128, "%ld", static_cast<long int>(int_val.value()));
    return str;
    break;
  }
  case RECD_COUNTER: {
    auto count_val{RecGetRecordCounter(arg)};
    if (!count_val) {
      goto not_found;
    }
    str = static_cast<char *>(ats_malloc(128));
    snprintf(str, 128, "%ld", static_cast<long int>(count_val.value()));
    return str;
    break;
  }
  default:
    goto not_found;
    break;
  }

not_found:
  Warning("%s: unable to find parameter %s", source, arg);
  return nullptr;
}

/**
 * Load the global plugins listed in a legacy-format plugin.config.
 *
 * @param[in] path The plugin.config file to read.
 * @param[in] validateOnly Whether to only check that each plugin loads, without initializing it.
 * @return Whether the file was read and every plugin in it loaded.
 */
static bool
plugin_init(char const *path, bool validateOnly)
{
  char  line[1024], *p;
  char *argv[MAX_PLUGIN_ARGS + 1]; // a full line still leaves room for the terminating nullptr
  char *vars[MAX_PLUGIN_ARGS];
  int   argc;
  int   fd;
  int   i;
  bool  retVal     = true;
  int   load_index = 0;

  plugin_dir_init();

  s_plugin_load_summary.source = ts::filename::PLUGIN;
  s_plugin_load_summary.entries.clear();

  Note("%s loading ...", ts::filename::PLUGIN);
  fd = open(path, O_RDONLY);
  if (fd < 0) {
    Warning("%s failed to load: %d, %s", ts::filename::PLUGIN, errno, strerror(errno));
    return false;
  }

  while (ink_file_fd_readline(fd, sizeof(line) - 1, line) > 0) {
    argc = 0;
    p    = line;

    // strip leading white space and test for comment or blank line
    while (*p && ParseRules::is_wslfcr(*p)) {
      ++p;
    }
    if ((*p == '\0') || (*p == '#')) {
      continue;
    }

    // not comment or blank, so rip line into tokens
    while (true) {
      while (*p && ParseRules::is_wslfcr(*p)) {
        ++p;
      }
      if ((*p == '\0') || (*p == '#')) {
        break; // EOL
      }

      // Check the limit only when another token follows, so the trailing whitespace or # comment of a line with
      // exactly MAX_PLUGIN_ARGS tokens does not trip it.
      if (argc >= MAX_PLUGIN_ARGS) {
        Warning("Exceeded max number of args (%d) for plugin: [%s]", MAX_PLUGIN_ARGS, argc > 0 ? argv[0] : "???");
        break;
      }

      if (*p == '\"') {
        p += 1;

        argv[argc++] = p;

        while (*p && (*p != '\"')) {
          p += 1;
        }
        if (*p == '\0') {
          break;
        }
        *p++ = '\0';
      } else {
        argv[argc++] = p;

        while (*p && !ParseRules::is_wslfcr(*p) && (*p != '#')) {
          p += 1;
        }
        if ((*p == '\0') || (*p == '#')) {
          break;
        }
        *p++ = '\0';
      }
    }

    for (i = 0; i < argc; i++) {
      vars[i] = plugin_expand(argv[i], ts::filename::PLUGIN);
      if (vars[i]) {
        argv[i] = vars[i];
      }
    }

    argv[argc] = nullptr;

    ++load_index;
    std::string plugin_name = (argc > 0) ? argv[0] : "unknown";

    retVal = single_plugin_init(argc, argv, validateOnly);

    s_plugin_load_summary.entries.push_back({std::move(plugin_name), -1, true, retVal, load_index});

    for (i = 0; i < argc; i++) {
      ats_free(vars[i]);
    }
  }

  close(fd);
  if (retVal) {
    Note("%s finished loading", ts::filename::PLUGIN);
  } else {
    Error("%s failed to load", ts::filename::PLUGIN);
  }
  return retVal;
}

namespace
{
/// Records whether each YAML document is empty, without building it.
class YAMLDocumentEmptiness : public YAML::EventHandler
{
public:
  /// One entry per document, true if the document is only a null.
  std::vector<bool> empty;

  void
  OnDocumentStart(const YAML::Mark &mark) override
  {
    // yaml-cpp reports a token that cannot start a node, such as a stray ","
    // after "---", as an empty document without consuming it, so the next
    // document starts at the same place and the walk would never end.
    if (_started && mark.pos <= _last_start) {
      throw YAML::ParserException(mark, "unexpected token");
    }
    _started    = true;
    _last_start = mark.pos;
    _root_seen  = false;
  }
  // A document always reports its root node before it ends, and a root alias
  // fails as an undefined anchor before it is reported, so neither the end of
  // a document nor an alias can be a document's root.
  void
  OnDocumentEnd() override
  {
  }
  void
  OnAlias(const YAML::Mark &, YAML::anchor_t) override
  {
  }
  void
  OnNull(const YAML::Mark &, YAML::anchor_t) override
  {
    root(true);
  }
  void
  OnScalar(const YAML::Mark &, const std::string &, YAML::anchor_t, const std::string &) override
  {
    root(false);
  }
  void
  OnSequenceStart(const YAML::Mark &, const std::string &, YAML::anchor_t, YAML::EmitterStyle::value) override
  {
    root(false);
  }
  void
  OnSequenceEnd() override
  {
  }
  void
  OnMapStart(const YAML::Mark &, const std::string &, YAML::anchor_t, YAML::EmitterStyle::value) override
  {
    root(false);
  }
  void
  OnMapEnd() override
  {
  }

private:
  // The first node event of a document is its root.
  void
  root(bool is_null)
  {
    if (!_root_seen) {
      _root_seen = true;
      empty.push_back(is_null);
    }
  }

  bool _root_seen  = false;
  bool _started    = false;
  int  _last_start = 0;
};

/// Return, for each YAML document in @a text, whether it is empty. Throws
/// YAML::Exception if any document is malformed.
std::vector<bool>
yaml_document_emptiness(const std::string &text)
{
  std::istringstream    in(text);
  YAML::Parser          parser(in);
  YAMLDocumentEmptiness events;

  while (parser.HandleNextDocument(events)) {}
  return events.empty;
}

/// The first of @a keys that @a map repeats, and the line of the repeat.
/// yaml-cpp accepts a repeated mapping key and a lookup returns the first
/// value, so a later value would be dropped unseen.
std::optional<std::pair<std::string, int>>
repeated_key(const YAML::Node &map, std::initializer_list<std::string_view> keys)
{
  std::vector<std::string> seen;
  for (const auto &kv : map) {
    if (!kv.first.IsScalar() || std::find(keys.begin(), keys.end(), kv.first.Scalar()) == keys.end()) {
      continue;
    }
    if (std::find(seen.begin(), seen.end(), kv.first.Scalar()) != seen.end()) {
      return std::make_pair(kv.first.Scalar(), kv.first.Mark().line + 1);
    }
    seen.push_back(kv.first.Scalar());
  }
  return std::nullopt;
}
} // namespace

config::ConfigResult<PluginYAMLEntries>
parse_plugin_yaml(const char *yaml_path)
{
  config::ConfigResult<PluginYAMLEntries> result;
  YAML::Node                              root;

  // O_NONBLOCK keeps the open of a FIFO from waiting for a writer, so the file
  // type check below can reject it. Checking the descriptor rather than the
  // path tests the file that is actually read.
  ats_scoped_fd fd(open(yaml_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (fd < 0) {
    int const err = errno;
    // open() follows a symbolic link, so one whose target is missing fails as
    // if there were no file at all. Say so, since the link itself is there.
    if (struct stat st; err == ENOENT && lstat(yaml_path, &st) == 0 && S_ISLNK(st.st_mode)) {
      result.errata.note(ERRATA_ERROR, "failed to open: {} (the target of the symbolic link is missing)", strerror(err));
    } else {
      result.errata.note(ERRATA_ERROR, "failed to open: {}", strerror(err));
    }
    return result;
  }
  if (struct stat st; fstat(fd, &st) != 0) {
    result.errata.note(ERRATA_ERROR, "failed to stat: {}", strerror(errno));
    return result;
  } else if (!S_ISREG(st.st_mode)) {
    result.errata.note(ERRATA_ERROR, "not a regular file");
    return result;
  }

  // Read with read() rather than YAML::LoadFile() or any other stream read. A
  // stream may report a failed read as end of file (libc++ does), which would
  // hand an empty or truncated file to the parser as if it were the whole file.
  std::string text;
  for (char buf[4096];;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      text.append(buf, n);
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      result.errata.note(ERRATA_ERROR, "failed to read: {}", strerror(errno));
      return result;
    }
  }

  try {
    // YAML::Load() builds only the first document and never parses the rest,
    // so anything in a later document would be dropped and a malformed later
    // document would go unreported. YAML::LoadAll() stops at a null document
    // too. So refuse any document after the first that is not empty, even
    // when the first is empty, and accept empty ones such as a trailing "---".
    auto empty = yaml_document_emptiness(text);
    for (size_t i = 1; i < empty.size(); ++i) {
      if (!empty[i]) {
        result.errata.note(ERRATA_ERROR, "YAML document #{} is not empty, documents after the first must be empty", i + 1);
        return result;
      }
    }
    root = YAML::Load(text);
  } catch (const YAML::Exception &e) {
    result.errata.note(ERRATA_ERROR, "failed to parse: {}", e.what());
    return result;
  }

  // "plugins: []" followed by a second plugins list would load none of the
  // plugins that list names.
  if (root.IsMap()) {
    if (auto repeat = repeated_key(root, {"plugins"}); repeat) {
      result.errata.note(ERRATA_ERROR, "'plugins' key repeated at line {}", repeat->second);
      return result;
    }
  }

  // An empty file, or a plugins key whose entries are all commented out, names
  // no plugins. Treat it like an empty list rather than as an error.
  if (root.IsNull() || (root.IsMap() && root["plugins"] && root["plugins"].IsNull())) {
    return result;
  }

  // Subscripting a scalar document throws, so check for a map first.
  if (!root.IsMap() || !root["plugins"] || !root["plugins"].IsSequence()) {
    result.errata.note(ERRATA_ERROR, "missing or invalid 'plugins' sequence");
    return result;
  }

  struct IndexedEntry {
    int             seq_idx;
    PluginYAMLEntry entry;
  };

  std::vector<IndexedEntry> indexed;
  int                       seq_idx = 0;

  for (const auto &node : root["plugins"]) {
    PluginYAMLEntry entry;

    // A wrong node type or value (a scalar entry, "enabled: maybe") makes yaml-cpp throw.
    try {
      if (node.IsMap()) {
        if (auto repeat = repeated_key(node, {"path", "enabled", "load_order", "params", "config"}); repeat) {
          result.errata.note(ERRATA_ERROR, "plugin entry #{}: '{}' key repeated at line {}", seq_idx + 1, repeat->first,
                             repeat->second);
          return result;
        }
      }
      // as<std::string>() reads a null value as the text "null", so "path:" with
      // nothing after it is as missing as no path key at all.
      if (auto n = node["path"]; !n || n.IsNull()) {
        result.errata.note(ERRATA_ERROR, "plugin entry #{} missing required 'path' field", seq_idx + 1);
        return result;
      }
      entry.path = node["path"].as<std::string>();

      if (auto n = node["enabled"]; n) {
        entry.enabled = n.as<bool>();
      }
      if (auto n = node["load_order"]; n) {
        entry.load_order = n.as<int>();
        // A negative value reads as unset, so the plugin would load after every
        // ordered plugin instead of before them.
        if (entry.load_order < 0) {
          result.errata.note(ERRATA_ERROR, "plugin entry #{}: 'load_order' must not be negative", seq_idx + 1);
          return result;
        }
      }
      // A params key with no value passes no arguments, like an empty list. Any
      // other value that is not a list would drop the plugin's arguments unseen.
      if (auto n = node["params"]; n && !n.IsNull()) {
        if (!n.IsSequence()) {
          result.errata.note(ERRATA_ERROR, "plugin entry #{}: 'params' must be a list", seq_idx + 1);
          return result;
        }
        int item = 0;
        for (const auto &p : n) {
          ++item;
          // A null item would reach the plugin as the argument "null".
          if (p.IsNull()) {
            result.errata.note(ERRATA_ERROR, "plugin entry #{}: 'params' item #{} is empty", seq_idx + 1, item);
            return result;
          }
          entry.params.emplace_back(p.as<std::string>());
        }
      }
      // No inline file is written for an empty config, so the plugin would get
      // its first param where it expects the file.
      if (auto n = node["config"]; n) {
        if (n.IsNull()) {
          result.errata.note(ERRATA_ERROR, "plugin entry #{}: 'config' has no value", seq_idx + 1);
          return result;
        } else if (n.IsScalar()) {
          entry.config_literal = n.as<std::string>();
          if (entry.config_literal.empty()) {
            result.errata.note(ERRATA_ERROR, "plugin entry #{}: 'config' is empty", seq_idx + 1);
            return result;
          }
        } else {
          result.errata.note(ERRATA_ERROR, "plugin '{}': 'config' must be a scalar (use literal block '|' for multi-line content)",
                             entry.path);
          return result;
        }
      }
    } catch (const YAML::Exception &e) {
      result.errata.note(ERRATA_ERROR, "plugin entry #{}: {}", seq_idx + 1, e.what());
      return result;
    }

    indexed.push_back({seq_idx++, std::move(entry)});
  }

  // seq_idx breaks ties, which keeps file order without std::stable_sort. The std::stable_sort
  // temporary buffer trips a GCC 14 -Wfree-nonheap-object false positive in optimized builds.
  std::sort(indexed.begin(), indexed.end(), [](const IndexedEntry &a, const IndexedEntry &b) {
    const bool a_has = a.entry.load_order >= 0;
    const bool b_has = b.entry.load_order >= 0;

    if (a_has != b_has) {
      return a_has;
    }
    if (a_has && a.entry.load_order != b.entry.load_order) {
      return a.entry.load_order < b.entry.load_order;
    }
    return a.seq_idx < b.seq_idx;
  });

  result.value.reserve(indexed.size());
  for (auto &[_, entry] : indexed) {
    result.value.emplace_back(std::move(entry));
  }

  return result;
}

namespace
{
/// True if flock() failed with @a err because the file system has no locks,
/// such as an NFS mount without a lock daemon.
bool
flock_unsupported(int err)
{
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
  if (err == ENOTSUP) {
    return true;
  }
#endif
  return err == ENOLCK || err == EOPNOTSUPP || err == EINVAL;
}

/// Zero if @a path names the file open on @a fd, ENOENT if it names no file
/// or another file, or the errno of a failed fstat() or lstat().
int
check_names_open_file(int fd, const char *path)
{
  struct stat held, named;
  if (fstat(fd, &held) != 0 || lstat(path, &named) != 0) {
    return errno;
  }
  return held.st_dev == named.st_dev && held.st_ino == named.st_ino ? 0 : ENOENT;
}

std::mutex                             s_live_checks_mutex; ///< Guards s_live_checks and each listed one's _check_files.
std::vector<const InlineConfigFiles *> s_live_checks;       ///< The config checks that exist in this process.
DiagsCleanupFunc                       s_prior_diags_cleanup = nullptr;
std::once_flag                         s_diags_cleanup_installed;
} // namespace

/// Diags cleanup function, run by Fatal() before it ends the process with
/// _exit(), which skips the InlineConfigFiles destructor. The process still
/// holds each file's lock, so each name still leads to this check's file,
/// except on a file system without locks, where a starting traffic_server may
/// already have removed it. Diags may run this more than once; a later pass
/// finds the names gone.
void
InlineConfigFiles::remove_live_check_files()
{
  // try_lock: a lock held by a thread that no longer runs, as in a process
  // forked from a multithreaded one, would hang the exit. While the lock is
  // busy, as when another thread is listing a check's file or is in its own
  // Fatal(), files can stay; the next startup that runs as the check's user or
  // as root removes them.
  if (std::unique_lock lock{s_live_checks_mutex, std::try_to_lock}; lock.owns_lock()) {
    const pid_t self = getpid();
    for (const auto *check : s_live_checks) {
      // A process that a plugin forks inherits this list but did not make the files.
      if (check->_owner != self) {
        continue;
      }
      for (const auto &file : check->_check_files) {
        unlink(file.path.c_str());
      }
    }
  }
  if (s_prior_diags_cleanup != nullptr) {
    s_prior_diags_cleanup();
  }
}

InlineConfigFiles::InlineConfigFiles(std::string config_dir, bool is_check)
  : _config_dir(std::move(config_dir)), _is_check(is_check), _owner(getpid())
{
  if (!_is_check) {
    return;
  }
  // Installed once: a cleanup function set later may already call this one,
  // and putting this one back in front of it would make each call the other.
  std::call_once(s_diags_cleanup_installed, [] {
    if (Diags *d = diags(); d != nullptr) {
      s_prior_diags_cleanup = d->cleanup_func;
      d->cleanup_func       = remove_live_check_files;
    }
  });
  std::lock_guard lock{s_live_checks_mutex};
  s_live_checks.push_back(this);
}

InlineConfigFiles::~InlineConfigFiles()
{
  // Unlink before the lock is released: while this check holds it, startup
  // cleanup leaves the file alone, so the name is still this check's file. Each
  // file's descriptor, and with it the lock, closes after this destructor. The
  // check stays listed until its files are gone, so a Fatal() from a plugin
  // thread meanwhile still removes the rest.
  for (const auto &file : _check_files) {
    if (unlink(file.path.c_str()) != 0 && errno != ENOENT) {
      Warning("%s: failed to remove the inline config file %s: %s", ts::filename::PLUGIN_YAML, file.path.c_str(), strerror(errno));
    }
  }
  if (_is_check) {
    std::lock_guard lock{s_live_checks_mutex};
    std::erase(s_live_checks, this);
  }
}

config::ConfigResult<std::string>
InlineConfigFiles::write(const PluginYAMLEntry &entry, int index)
{
  config::ConfigResult<std::string> result;

  std::string_view stem{entry.path};
  if (auto pos = stem.rfind('/'); pos != std::string_view::npos) {
    stem = stem.substr(pos + 1);
  }
  if (auto pos = stem.rfind('.'); pos != std::string_view::npos) {
    stem = stem.substr(0, pos);
  }

  constexpr std::string_view suffix{".conf"};
  std::string                base{_config_dir};
  base.append("/.").append(stem).append("_inline_").append(std::to_string(index));

  std::string   path;
  ats_scoped_fd fd;
  if (_is_check) {
    // cleanup_inline_configs() matches the .check. name too, so the next
    // startup removes the files of a check that crashed, when it runs as the
    // check's user or as root. A starting traffic_server can remove the new
    // file before this check locks it; the name then no longer leads to the
    // locked file, and the check makes another.
    constexpr int attempts = 5;
    for (int i = 0; !fd.isValid() && i < attempts; ++i) {
      path = base;
      path.append(".check.XXXXXX").append(suffix);
      ats_scoped_fd candidate{mkostemps(path.data(), suffix.size(), O_CLOEXEC)};
      if (!candidate.isValid()) {
        result.errata.note(ERRATA_ERROR, "failed to create the inline config file {}.check.XXXXXX{} for {}: {}", base, suffix,
                           entry.path, strerror(errno));
        return result;
      }
      // mkostemps() creates the file with mode 0600 under the umask: startup's
      // mode for the same text without its group and other bits.
      int rc;
      while ((rc = flock(candidate.get(), LOCK_EX)) != 0 && errno == EINTR) {}
      if (rc != 0 && flock_unsupported(errno)) {
        Warning("%s: %s cannot be locked, so a traffic_server that starts during this check can remove it: %s",
                ts::filename::PLUGIN_YAML, path.c_str(), strerror(errno));
        rc = 0;
      }
      if (rc != 0) {
        int err = errno;
        unlink(path.c_str());
        result.errata.note(ERRATA_ERROR, "failed to lock the inline config file {} for {}: {}", path, entry.path, strerror(err));
        return result;
      }
      if (int err = check_names_open_file(candidate.get(), path.c_str()); err == 0) {
        fd = candidate.release();
      } else if (err != ENOENT) {
        // The name may still be this check's file, so remove it.
        unlink(path.c_str());
        result.errata.note(ERRATA_ERROR, "failed to check the inline config file {} for {}: {}", path, entry.path, strerror(err));
        return result;
      }
    }
    if (!fd.isValid()) {
      result.errata.note(ERRATA_ERROR,
                         "failed to create the inline config file {}.check.XXXXXX{} for {}: another process removed each of the {} "
                         "files made for it",
                         base, suffix, entry.path, attempts);
      return result;
    }
  } else {
    path = base;
    path.append(suffix);
    fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (!fd.isValid()) {
      result.errata.note(ERRATA_ERROR, "failed to create the inline config file {} for {}: {}", path, entry.path, strerror(errno));
      return result;
    }
  }

  // A check lists the file before writing it, so a Fatal() from another
  // plugin thread meanwhile still removes it.
  int out = fd.get();
  if (_is_check) {
    std::lock_guard lock{s_live_checks_mutex};
    _check_files.push_back({path, ats_scoped_fd{fd.release()}});
    out = _check_files.back().fd.get();
  }

  auto n   = ::write(out, entry.config_literal.data(), entry.config_literal.size());
  int  err = errno;

  if (n < 0) {
    result.errata.note(ERRATA_ERROR, "failed to write the inline config file {} for {}: {}", path, entry.path, strerror(err));
    return result;
  } else if (static_cast<size_t>(n) != entry.config_literal.size()) {
    result.errata.note(ERRATA_ERROR, "failed to write the inline config file {} for {}: wrote {} of {} bytes", path, entry.path, n,
                       entry.config_literal.size());
    return result;
  }
  // A file system such as NFS can report a failed write only at close(). A
  // check keeps its file open, and locked, until it is done.
  if (!_is_check && close(fd.release()) != 0) {
    result.errata.note(ERRATA_ERROR, "failed to write the inline config file {} for {}: {}", path, entry.path, strerror(errno));
    return result;
  }

  result.value = std::move(path);
  return result;
}

/// Build the argv for a single plugin: [path, inline_config_path?, params...],
/// writing the inline config file, if any, with @a inline_files. The caller
/// expands $record arguments. Returns the reason if the argv cannot be built.
static config::ConfigResult<std::vector<std::string>>
build_plugin_args(const PluginYAMLEntry &entry, int index, InlineConfigFiles &inline_files)
{
  config::ConfigResult<std::vector<std::string>> result;
  auto                                          &args = result.value;
  args.emplace_back(entry.path);

  if (!entry.config_literal.empty()) {
    auto path = inline_files.write(entry, index);
    if (!path.ok()) {
      result.errata = std::move(path.errata);
      return result;
    }
    args.emplace_back(std::move(path.value));
  }

  for (const auto &p : entry.params) {
    args.emplace_back(p);
  }

  return result;
}

static void
log_plugin_load_summary(int loaded, int disabled)
{
  Note("%s: %d plugins loaded, %d disabled", ts::filename::PLUGIN_YAML, loaded, disabled);

  for (const auto &e : s_plugin_load_summary.entries) {
    if (e.enabled) {
      if (e.load_order >= 0) {
        Note("  #%d %-30s load_order: %-5d loaded", e.index, e.path.c_str(), e.load_order);
      } else {
        Note("  #%d %-30s                 loaded", e.index, e.path.c_str());
      }
    } else {
      Note("  -- %-30s                 disabled", e.path.c_str());
    }
  }
}

namespace
{
/// Remove a config check's inline file unless a running check holds its lock
/// or this process cannot open it.
void
remove_unlocked_check_file(const std::filesystem::path &path)
{
  // O_NONBLOCK keeps a FIFO put in place of the file from blocking startup.
  ats_scoped_fd fd{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
  if (!fd.isValid()) {
    int err = errno;
    // A check never makes a link, so a link to a regular file with a check's
    // name is removed; FreeBSD reports one as EMLINK. Only the user that ran a
    // check can read its file, so a file this traffic_server cannot read may
    // be another user's running check, and it stays.
    if (err == ELOOP || err == EMLINK) {
      std::error_code ec;
      if (!std::filesystem::remove(path, ec) && ec) {
        Warning("%s: failed to remove the inline config file %s: %s", ts::filename::PLUGIN_YAML, path.c_str(),
                ec.message().c_str());
      }
    } else if (err != ENOENT) {
      Warning("%s: left the inline config file %s, which may be another user's config check: %s", ts::filename::PLUGIN_YAML,
              path.c_str(), strerror(err));
    }
    return;
  }
  // A shared lock conflicts with a running check's exclusive one, and needs
  // only read access where the kernel emulates flock() with fcntl() locks.
  if (flock(fd.get(), LOCK_SH | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      return;
    }
    if (!flock_unsupported(errno)) {
      Warning("%s: left the inline config file %s: %s", ts::filename::PLUGIN_YAML, path.c_str(), strerror(errno));
      return;
    }
  }
  // Only unlink the name if it still leads to the file that was locked.
  if (int err = check_names_open_file(fd.get(), path.c_str()); err != 0) {
    if (err != ENOENT) {
      Warning("%s: left the inline config file %s: %s", ts::filename::PLUGIN_YAML, path.c_str(), strerror(err));
    }
  } else if (unlink(path.c_str()) != 0 && errno != ENOENT) {
    Warning("%s: failed to remove the inline config file %s: %s", ts::filename::PLUGIN_YAML, path.c_str(), strerror(errno));
  }
}
} // namespace

void
cleanup_inline_configs(const std::string &config_dir)
{
  std::error_code ec;

  try {
    for (const auto &entry : std::filesystem::directory_iterator(config_dir, ec)) {
      if (std::error_code type_ec; !entry.is_regular_file(type_ec)) {
        continue;
      }
      auto name = entry.path().filename().string();
      if (name.front() == '.' && name.find("_inline_") != std::string::npos && name.ends_with(".conf")) {
        if (name.find(".check.") != std::string::npos) {
          remove_unlocked_check_file(entry.path());
        } else if (std::error_code rm_ec; !std::filesystem::remove(entry.path(), rm_ec) && rm_ec) {
          Warning("%s: failed to remove the inline config file %s: %s", ts::filename::PLUGIN_YAML, entry.path().c_str(),
                  rm_ec.message().c_str());
        }
      }
    }
  } catch (const std::exception &e) {
    Error("%s: error cleaning up inline config files: %s", ts::filename::PLUGIN_YAML, e.what());
  }
  if (ec) {
    Warning("%s: failed to read %s to remove inline config files: %s", ts::filename::PLUGIN_YAML, config_dir.c_str(),
            ec.message().c_str());
  }
}

bool
plugin_yaml_init(bool validateOnly)
{
  plugin_dir_init();

  ats_scoped_str yaml_path;

  if (!validateOnly) {
    cleanup_inline_configs(RecConfigReadConfigDir());
  }

  // A plugin.yaml that cannot be loaded as written stops startup, rather than
  // leaving traffic_server running without the plugins it names. A config
  // check only reports it.
  auto fail = [validateOnly](const std::string &message) {
    if (validateOnly) {
      Error("%s", message.c_str());
    } else {
      Emergency("%s", message.c_str());
    }
    return false;
  };

  yaml_path = RecConfigReadConfigPath(nullptr, ts::filename::PLUGIN_YAML);
  // Read the deprecated plugin.config only when there is no plugin.yaml at all;
  // startup refuses to run when both are present. This uses lstat() because
  // access() and stat() follow a symbolic link, so a link whose target is
  // missing would look the same as no plugin.yaml. A plugin.yaml that is there
  // but cannot be loaded is reported by parse_plugin_yaml().
  if (struct stat st; lstat(yaml_path, &st) != 0) {
    if (errno != ENOENT) {
      return fail(std::string(ts::filename::PLUGIN_YAML) + ": " + strerror(errno));
    }
    // When plugin.config is missing too, plugin_init() reports it, as releases before plugin.yaml did.
    ats_scoped_str legacy_path{RecConfigReadConfigPath(nullptr, ts::filename::PLUGIN)};

    return plugin_init(legacy_path.get(), validateOnly);
  }

  // Startup refuses both files before this runs, but verify_config skips that
  // check because it may be pointed at another configuration directory.
  if (ats_scoped_str legacy_path{RecConfigReadConfigPath(nullptr, ts::filename::PLUGIN)}; access(legacy_path, F_OK) == 0) {
    return fail(std::string(legacy_path.get()) + " and " + yaml_path.get() +
                " both exist, so the one that lists the intended plugins is ambiguous. Convert plugin.config with "
                "'traffic_ctl config convert plugin_config plugin.config plugin.yaml' if it holds them, then remove it.");
  }

  Note("%s loading ...", ts::filename::PLUGIN_YAML);

  auto result = parse_plugin_yaml(yaml_path.get());
  if (!result.ok()) {
    return fail(std::string(ts::filename::PLUGIN_YAML) + ": " + std::string(result.errata.front().text()));
  }

  s_plugin_load_summary.source = ts::filename::PLUGIN_YAML;
  s_plugin_load_summary.entries.clear();

  InlineConfigFiles inline_files(RecConfigReadConfigDir(), validateOnly);

  bool retVal   = true;
  int  index    = 0;
  int  loaded   = 0;
  int  disabled = 0;

  for (const auto &entry : result.value) {
    ++index;

    if (!entry.enabled) {
      Note("plugin #%d skipped: %s (enabled: false)", index, entry.path.c_str());
      s_plugin_load_summary.entries.push_back({entry.path, entry.load_order, false, false, index});
      ++disabled;
      continue;
    }

    auto built = build_plugin_args(entry, index, inline_files);
    if (!built.ok()) {
      return fail(std::string(ts::filename::PLUGIN_YAML) + ": " + std::string(built.errata.front().text()));
    }
    auto &args = built.value;

    if (args.size() > MAX_PLUGIN_ARGS) {
      Warning("%s: plugin '%s' has %zu args, exceeds typical max (%d)", ts::filename::PLUGIN_YAML, entry.path.c_str(), args.size(),
              MAX_PLUGIN_ARGS);
    }

    std::vector<char *> argv_ptrs;
    std::vector<char *> expanded;

    for (auto &a : args) {
      char *var = plugin_expand(a.data(), ts::filename::PLUGIN_YAML);
      expanded.emplace_back(var);
      argv_ptrs.emplace_back(var ? var : a.data());
    }
    argv_ptrs.emplace_back(nullptr);

    if (entry.load_order >= 0) {
      Note("plugin #%d loading: %s (load_order: %d)", index, entry.path.c_str(), entry.load_order);
    } else {
      Note("plugin #%d loading: %s", index, entry.path.c_str());
    }

    retVal = single_plugin_init(static_cast<int>(args.size()), argv_ptrs.data(), validateOnly);
    s_plugin_load_summary.entries.push_back({entry.path, entry.load_order, true, retVal, index});
    ++loaded;

    for (auto *v : expanded) {
      ats_free(v);
    }

    if (!retVal) {
      break;
    }
  }

  if (!retVal) {
    return fail(std::string(ts::filename::PLUGIN_YAML) + " failed to load");
  }
  log_plugin_load_summary(loaded, disabled);
  return true;
}
