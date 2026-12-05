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
#include <algorithm>
#include <filesystem>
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

bool
plugin_init(bool validateOnly)
{
  ats_scoped_str path;
  char           line[1024], *p;
  char          *argv[MAX_PLUGIN_ARGS + 1]; // a full line still leaves room for the terminating nullptr
  char          *vars[MAX_PLUGIN_ARGS];
  int            argc;
  int            fd;
  int            i;
  bool           retVal     = true;
  int            load_index = 0;

  plugin_dir_init();

  s_plugin_load_summary.source = ts::filename::PLUGIN;
  s_plugin_load_summary.entries.clear();

  Note("%s loading ...", ts::filename::PLUGIN);
  path = RecConfigReadConfigPath(nullptr, ts::filename::PLUGIN);
  fd   = open(path, O_RDONLY);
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
  // fails as an undefined anchor before it is reported, so neither event can
  // be a document's root.
  void
  OnDocumentEnd() override
  {
  }
  void
  OnNull(const YAML::Mark &, YAML::anchor_t) override
  {
    root(true);
  }
  void
  OnAlias(const YAML::Mark &, YAML::anchor_t) override
  {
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
      result.errata.note("failed to open: {} (the target of the symbolic link is missing)", strerror(err));
    } else {
      result.errata.note("failed to open: {}", strerror(err));
    }
    return result;
  }
  if (struct stat st; fstat(fd, &st) != 0) {
    result.errata.note("failed to stat: {}", strerror(errno));
    return result;
  } else if (!S_ISREG(st.st_mode)) {
    result.errata.note("not a regular file");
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
      result.errata.note("failed to read: {}", strerror(errno));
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
        result.errata.note("YAML document #{} is not empty, documents after the first must be empty", i + 1);
        return result;
      }
    }
    root = YAML::Load(text);
  } catch (const YAML::Exception &e) {
    result.errata.note("failed to parse: {}", e.what());
    return result;
  }

  // yaml-cpp accepts a repeated mapping key and a lookup returns the first
  // value, so "plugins: []" followed by a second plugins list would load none
  // of the plugins that list names.
  if (root.IsMap()) {
    bool seen = false;
    for (const auto &kv : root) {
      if (kv.first.IsScalar() && kv.first.Scalar() == "plugins") {
        if (seen) {
          result.errata.note("'plugins' key repeated at line {}", kv.first.Mark().line + 1);
          return result;
        }
        seen = true;
      }
    }
  }

  // An empty file, or a plugins key whose entries are all commented out, names
  // no plugins. Treat it like an empty list rather than as an error.
  if (root.IsNull() || (root.IsMap() && root["plugins"] && root["plugins"].IsNull())) {
    return result;
  }

  // Subscripting a scalar document throws, so check for a map first.
  if (!root.IsMap() || !root["plugins"] || !root["plugins"].IsSequence()) {
    result.errata.note("missing or invalid 'plugins' sequence");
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
      // as<std::string>() reads a null value as the text "null", so "path:" with
      // nothing after it is as missing as no path key at all.
      if (auto n = node["path"]; !n || n.IsNull()) {
        result.errata.note("plugin entry #{} missing required 'path' field", seq_idx + 1);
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
          result.errata.note("plugin entry #{}: 'load_order' must not be negative", seq_idx + 1);
          return result;
        }
      }
      // A params key with no value passes no arguments, like an empty list. Any
      // other value that is not a list would drop the plugin's arguments unseen.
      if (auto n = node["params"]; n && !n.IsNull()) {
        if (!n.IsSequence()) {
          result.errata.note("plugin entry #{}: 'params' must be a list", seq_idx + 1);
          return result;
        }
        int item = 0;
        for (const auto &p : n) {
          ++item;
          // A null item would reach the plugin as the argument "null".
          if (p.IsNull()) {
            result.errata.note("plugin entry #{}: 'params' item #{} is empty", seq_idx + 1, item);
            return result;
          }
          entry.params.emplace_back(p.as<std::string>());
        }
      }
      if (auto n = node["config"]; n) {
        if (n.IsScalar()) {
          entry.config_literal = n.as<std::string>();
        } else {
          result.errata.note("plugin '{}': 'config' must be a scalar (use literal block '|' for multi-line content)", entry.path);
          return result;
        }
      }
    } catch (const YAML::Exception &e) {
      result.errata.note("plugin entry #{}: {}", seq_idx + 1, e.what());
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
/// Where inline config files are written. That is the config directory, except
/// for a config check, which gets a temporary directory of its own under
/// $TMPDIR or /tmp, made on first use and removed with this object (a check
/// that a plugin ends with Fatal() leaves it behind). A check that wrote to the
/// config directory would replace the files a running traffic_server's plugins
/// were started with, and a plugin that rereads its file on a configuration
/// reload would then pick up text that was only meant to be checked.
class InlineConfigDir
{
public:
  explicit InlineConfigDir(bool is_check) : _is_check(is_check) {}
  InlineConfigDir(const InlineConfigDir &)            = delete;
  InlineConfigDir &operator=(const InlineConfigDir &) = delete;

  ~InlineConfigDir()
  {
    if (!_temp_dir.empty()) {
      std::error_code ec; // Best effort: a destructor must not throw.
      std::filesystem::remove_all(_temp_dir, ec);
    }
  }

  /// Return the directory, or the reason it could not be made.
  config::ConfigResult<std::string>
  get()
  {
    config::ConfigResult<std::string> result;

    if (!_is_check) {
      result.value = RecConfigReadConfigDir();
    } else if (!_temp_dir.empty()) {
      result.value = _temp_dir;
    } else {
      std::error_code       ec;
      std::filesystem::path base = std::filesystem::temp_directory_path(ec);
      if (ec || base.empty()) {
        base = "/tmp";
      }
      // Some plugins, such as header_rewrite, resolve a relative path against
      // the config directory, so a relative TMPDIR would point them elsewhere.
      if (auto abs = std::filesystem::absolute(base, ec); !ec) {
        base = std::move(abs);
      }
      std::string path = (base / "trafficserver_plugin_yaml.XXXXXX").string();
      if (mkdtemp(path.data()) == nullptr) {
        int const err = errno;
        result.errata.note("failed to create a directory for inline config files in {}: {}", base.string(), strerror(err));
      } else {
        _temp_dir = result.value = std::move(path);
      }
    }
    return result;
  }

private:
  bool        _is_check; ///< True for a config check, which writes to a temporary directory.
  std::string _temp_dir; ///< The check's temporary directory, once made.
};
} // namespace

/// Write inline config content to a file in @a dir. Returns its path, or the
/// reason it could not be written.
static config::ConfigResult<std::string>
write_inline_config(const PluginYAMLEntry &entry, int index, const std::string &dir)
{
  config::ConfigResult<std::string> result;
  char                              tmp_path[PATH_NAME_MAX];

  std::string_view stem{entry.path};
  if (auto pos = stem.rfind('/'); pos != std::string_view::npos) {
    stem = stem.substr(pos + 1);
  }
  if (auto pos = stem.rfind('.'); pos != std::string_view::npos) {
    stem = stem.substr(0, pos);
  }

  snprintf(tmp_path, sizeof(tmp_path), "%s/.%.*s_inline_%d.conf", dir.c_str(), static_cast<int>(stem.size()), stem.data(), index);

  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    result.errata.note("failed to create the inline config file {} for {}: {}", std::string_view{tmp_path}, entry.path,
                       strerror(errno));
    return result;
  }

  auto n   = write(fd, entry.config_literal.data(), entry.config_literal.size());
  int  err = errno;
  close(fd);

  if (n < 0) {
    result.errata.note("failed to write the inline config file {} for {}: {}", std::string_view{tmp_path}, entry.path,
                       strerror(err));
    return result;
  } else if (static_cast<size_t>(n) != entry.config_literal.size()) {
    result.errata.note("failed to write the inline config file {} for {}: wrote {} of {} bytes", std::string_view{tmp_path},
                       entry.path, n, entry.config_literal.size());
    return result;
  }

  result.value = tmp_path;
  return result;
}

/// Build the argv for a single plugin: [path, inline_config_path?, params...],
/// writing the inline config file, if any, to @a inline_dir. The caller expands
/// $record arguments. Returns the reason if the argv cannot be built.
static config::ConfigResult<std::vector<std::string>>
build_plugin_args(const PluginYAMLEntry &entry, int index, InlineConfigDir &inline_dir)
{
  config::ConfigResult<std::vector<std::string>> result;
  auto                                          &args = result.value;
  args.emplace_back(entry.path);

  if (!entry.config_literal.empty()) {
    auto dir = inline_dir.get();
    if (!dir.ok()) {
      result.errata = std::move(dir.errata);
      return result;
    }
    auto path = write_inline_config(entry, index, dir.value);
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

static void
cleanup_inline_configs()
{
  std::string     config_dir = RecConfigReadConfigDir();
  std::error_code ec;

  try {
    for (const auto &entry : std::filesystem::directory_iterator(config_dir, ec)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      auto name = entry.path().filename().string();
      if (name.front() == '.' && name.find("_inline_") != std::string::npos && name.ends_with(".conf")) {
        std::filesystem::remove(entry.path(), ec);
      }
    }
  } catch (const std::exception &e) {
    Error("%s: error cleaning up inline config files: %s", ts::filename::PLUGIN_YAML, e.what());
  }
}

bool
plugin_yaml_init(bool validateOnly)
{
  plugin_dir_init();

  ats_scoped_str yaml_path;

  if (!validateOnly) {
    cleanup_inline_configs();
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
  // Fall back to plugin.config only when there is no plugin.yaml at all. This
  // uses lstat() because access() and stat() follow a symbolic link, so a link
  // whose target is missing would look the same as no plugin.yaml. A plugin.yaml
  // that is there but cannot be loaded is reported by parse_plugin_yaml().
  if (struct stat st; lstat(yaml_path, &st) != 0) {
    if (errno != ENOENT) {
      return fail(std::string(ts::filename::PLUGIN_YAML) + ": " + strerror(errno));
    }
    return plugin_init(validateOnly);
  }

  Note("%s loading ...", ts::filename::PLUGIN_YAML);

  auto result = parse_plugin_yaml(yaml_path.get());
  if (!result.ok()) {
    return fail(std::string(ts::filename::PLUGIN_YAML) + ": " + std::string(result.errata.front().text()));
  }

  s_plugin_load_summary.source = ts::filename::PLUGIN_YAML;
  s_plugin_load_summary.entries.clear();

  InlineConfigDir inline_dir(validateOnly);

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

    auto built = build_plugin_args(entry, index, inline_dir);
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
