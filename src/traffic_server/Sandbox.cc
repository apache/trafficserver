/** @file

  Optional Landlock filesystem sandbox for traffic_server (Linux).

  After the switch to the unprivileged user and before any thread starts,
  traffic_server can restrict itself, with the Linux Landlock LSM, to the
  files it needs: read access to the configuration, plugins, certificates
  and system libraries, and read/write access to the runtime and log
  directories and the cache storage. Nothing can be executed. File
  descriptors opened earlier (listening sockets, the crash log pipe) keep
  working, since Landlock only checks new opens.

  @section license License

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

#include "Sandbox.h"

#include "config/storage.h"
#include "records/RecCore.h"
#include "records/RecHttp.h"
#include "tscore/Diags.h"
#include "tscore/Filenames.h"
#include "tscore/Layout.h"

#include <string>
#include <vector>

#if defined(__linux__) && __has_include(<linux/landlock.h>)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/landlock.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#define TS_HAS_LANDLOCK 1
#endif

#if TS_HAS_LANDLOCK
namespace
{
enum class Access {
  READ,   ///< Read files and list directories.
  WRITE,  ///< Also create, change, rename and remove files.
  SOCKET, ///< Only create and remove entries in a directory, for a Unix domain listener's socket file.
};

struct Rule {
  std::string path;
  Access      access;
  bool        required; // fatal if it cannot be opened
};

// Read-only system paths: shared libraries (also loaded later by plugins),
// resolver and time zone data, CA bundles, and hardware topology (hwloc).
const char *const system_read_paths[] = {
  "/usr",
  "/lib",
  "/lib32",
  "/lib64",
  "/etc/ld.so.cache",
  "/etc/localtime",
  "/etc/hosts",
  "/etc/host.conf",
  "/etc/resolv.conf",
  "/etc/nsswitch.conf",
  "/etc/gai.conf",
  "/etc/services",
  "/etc/protocols",
  "/etc/passwd",
  "/etc/group",
  "/etc/ssl",
  "/etc/pki",
  "/etc/crypto-policies",
  "/proc",
  "/sys",
  "/dev/urandom",
  "/dev/random",
};

uint64_t
handled_rights(int abi)
{
  uint64_t rights = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
                    LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
                    LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
                    LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
                    LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
  if (abi >= 2) {
    rights |= LANDLOCK_ACCESS_FS_REFER;
  }
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
  if (abi >= 3) {
    rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
  }
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
  if (abi >= 5) {
    rights |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
  }
#endif
  return rights;
}

// Rights to grant for a path. Directory-only rights must not be granted on
// a file, or landlock_add_rule(2) fails.
uint64_t
rule_rights(Access access, struct stat const &st)
{
  if (access == Access::SOCKET) {
    return S_ISDIR(st.st_mode) ? (LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_REMOVE_FILE) : 0;
  }

  uint64_t file = LANDLOCK_ACCESS_FS_READ_FILE;
  uint64_t dir  = LANDLOCK_ACCESS_FS_READ_DIR;

  if (access == Access::WRITE) {
    file |= LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    file |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
    // Raw cache devices are sized with ioctl(BLKGETSIZE64).
    if (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) {
      file |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
    }
#endif
    dir |= LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR |
           LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO;
#ifdef LANDLOCK_ACCESS_FS_REFER
    dir |= LANDLOCK_ACCESS_FS_REFER; // log rotation renames files
#endif
  }
  return S_ISDIR(st.st_mode) ? (file | dir) : file;
}

void
add_record_paths(std::vector<Rule> &rules, const char *record, Access access)
{
  auto value = RecGetRecordStringAlloc(record);
  if (!value) {
    return;
  }
  std::string const &list = *value;
  size_t             pos  = 0;
  while (pos < list.size()) {
    size_t start = list.find_first_not_of(" \t,", pos);
    if (start == std::string::npos) {
      break;
    }
    size_t end = list.find_first_of(" \t,", start);
    if (end == std::string::npos) {
      end = list.size();
    }
    rules.push_back({Layout::get()->relative(list.substr(start, end - start)), access, true});
    pos = end;
  }
}

void
add_record_dir(std::vector<Rule> &rules, const char *record, Access access)
{
  auto value = RecGetRecordStringAlloc(record);
  if (value && !value->empty()) {
    rules.push_back({Layout::get()->relative(*value), access, false});
  }
}

std::vector<Rule>
build_rules(const char *accept_port_descriptor)
{
  std::vector<Rule> rules;

  rules.push_back({RecConfigReadConfigDir(), Access::READ, true});
  rules.push_back({RecConfigReadPluginDir(), Access::READ, false});
  rules.push_back({Layout::get()->libdir, Access::READ, false});
  rules.push_back({RecConfigReadRuntimeDir(), Access::WRITE, true});
  rules.push_back({RecConfigReadLogDir(), Access::WRITE, true});
  rules.push_back({"/dev/null", Access::WRITE, false});

  for (const char *record :
       {"proxy.config.body_factory.template_sets_dir", "proxy.config.ssl.server.cert.path",
        "proxy.config.ssl.server.private_key.path", "proxy.config.ssl.CA.cert.path", "proxy.config.ssl.client.cert.path",
        "proxy.config.ssl.client.private_key.path", "proxy.config.ssl.client.CA.cert.path", "proxy.config.ssl.ocsp.response.path",
        "proxy.config.hostdb.host_file.path"}) {
    add_record_dir(rules, record, Access::READ);
  }

  // Files named by records that may point outside the directories above.
  // Their directories are allowed, so that a file replaced by a rename is
  // still readable when the configuration is reloaded.
  auto parent_dir = [](std::string const &path) { return path.substr(0, path.find_last_of('/') + 1); };
  if (auto ticket_key = RecGetRecordStringAlloc("proxy.config.ssl.server.ticket_key.filename");
      ticket_key && !ticket_key->empty()) {
    auto cert_path = RecGetRecordStringAlloc("proxy.config.ssl.server.cert.path");
    rules.push_back(
      {parent_dir(Layout::relative_to(Layout::get()->relative(cert_path.value_or("")), *ticket_key)), Access::READ, false});
  }
  if (auto categories = RecGetRecordStringAlloc("proxy.config.cache.ip_categories.filename"); categories && !categories->empty()) {
    rules.push_back({parent_dir(RecConfigReadConfigPath("proxy.config.cache.ip_categories.filename")), Access::READ, false});
  }

  // The cache storage (files, directories or raw devices) is opened after
  // the sandbox is applied, so allow every span listed in the storage
  // configuration.
  config::StorageParser parser;
  auto                  storage = parser.parse(RecConfigReadConfigPath(nullptr, ts::filename::STORAGE));
  if (storage.ok()) {
    for (auto const &span : storage.value.spans) {
      rules.push_back({Layout::get()->relative(span.path), Access::WRITE, true});
    }
  }

  // The cache's POSIX shared memory segments live in /dev/shm. They are
  // also opened, to remove them, when the cache stops using them.
  if (RecGetRecordInt("proxy.config.cache.shm.enabled").value_or(0) != 0 ||
      RecGetRecordInt("proxy.config.cache.shm.purge_stale_on_start").value_or(0) != 0) {
    rules.push_back({"/dev/shm", Access::WRITE, false});
  }

  // Unix domain listeners are bound after the sandbox is applied. Their
  // directories get only the rights to replace the socket file.
  std::vector<HttpProxyPort> ports;
  if (!(accept_port_descriptor && HttpProxyPort::loadValue(ports, accept_port_descriptor))) {
    HttpProxyPort::loadConfig(ports);
  }
  for (auto const &port : ports) {
    if (port.m_family == AF_UNIX) {
      rules.push_back({parent_dir(port.m_unix_path._path), Access::SOCKET, true});
    }
  }

  for (const char *path : system_read_paths) {
    rules.push_back({path, Access::READ, false});
  }

  add_record_paths(rules, "proxy.config.sandbox.read_paths", Access::READ);
  add_record_paths(rules, "proxy.config.sandbox.write_paths", Access::WRITE);
  return rules;
}
} // namespace
#endif // TS_HAS_LANDLOCK

void
sandbox_init(const char *accept_port_descriptor)
{
  if (RecGetRecordInt("proxy.config.sandbox.landlock").value_or(0) == 0) {
    return;
  }

#if !TS_HAS_LANDLOCK
  Fatal("proxy.config.sandbox.landlock is set, but this build has no Landlock support");
#else
  int abi = static_cast<int>(syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION));
  if (abi < 1) {
    Fatal("proxy.config.sandbox.landlock is set, but the kernel does not support Landlock: %s", strerror(errno));
  }

  struct landlock_ruleset_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.handled_access_fs = handled_rights(abi);

  int ruleset_fd = static_cast<int>(syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
  if (ruleset_fd < 0) {
    Fatal("sandbox: cannot create the Landlock ruleset: %s", strerror(errno));
  }

  int n = 0;
  for (auto const &rule : build_rules(accept_port_descriptor)) {
    int fd = open(rule.path.c_str(), O_PATH | O_CLOEXEC);
    if (fd < 0) {
      if (rule.required) {
        Fatal("sandbox: cannot open %s: %s", rule.path.c_str(), strerror(errno));
      }
      continue;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
      close(fd);
      continue;
    }

    struct landlock_path_beneath_attr beneath;
    memset(&beneath, 0, sizeof(beneath));
    beneath.allowed_access = rule_rights(rule.access, st) & attr.handled_access_fs;
    beneath.parent_fd      = fd;
    if (syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &beneath, 0) != 0) {
      Fatal("sandbox: cannot add a Landlock rule for %s: %s", rule.path.c_str(), strerror(errno));
    }
    close(fd);
    ++n;
  }

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    Fatal("sandbox: cannot set no_new_privs: %s", strerror(errno));
  }
  if (syscall(SYS_landlock_restrict_self, ruleset_fd, 0) != 0) {
    Fatal("sandbox: cannot enforce the Landlock ruleset: %s", strerror(errno));
  }
  close(ruleset_fd);

  Note("sandbox: Landlock ABI %d, %d paths allowed", abi, n);
#endif
}
