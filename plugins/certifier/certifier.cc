/** @certifier.cc
  This plugin performs two basic tasks:
  1) Loads SSL certificates from file storage on demand. The total number of loaded certificates kept in memory can be configured.
  2) (Optional) Generates SSL certificates on demand. Generated certificates are written to file storage for later retrieval.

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

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <getopt.h>
#include <limits.h>

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/conf.h>
#include <openssl/x509v3.h>
#include <openssl/x509.h>
#include <openssl/rsa.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/md5.h>

#include <unordered_map> // cnDataMap
#include <queue>         // vconnQ
#include <string>        // std::string
#include <string_view>
#include <fstream> // ofstream
#include <memory>
#include <algorithm>

#include "ts/ts.h"

namespace
{
const char *PLUGIN_NAME = "certifier";

DbgCtl dbg_ctl{PLUGIN_NAME};
} // namespace

/// Override default delete for unique ptrs to openSSL objects
namespace std
{
template <> struct default_delete<X509> {
  void
  operator()(X509 *n)
  {
    X509_free(n);
  }
};
template <> struct default_delete<X509_REQ> {
  void
  operator()(X509_REQ *n)
  {
    X509_REQ_free(n);
  }
};
template <> struct default_delete<EVP_PKEY> {
  void
  operator()(EVP_PKEY *n)
  {
    EVP_PKEY_free(n);
  }
};
template <> struct default_delete<SSL_CTX> {
  void
  operator()(SSL_CTX *n)
  {
    SSL_CTX_free(n);
  }
};
} // namespace std

/// Name aliases for unique pts to openSSL objects
using scoped_X509      = std::unique_ptr<X509>;
using scoped_X509_REQ  = std::unique_ptr<X509_REQ>;
using scoped_EVP_PKEY  = std::unique_ptr<EVP_PKEY>;
using scoped_SSL_CTX   = std::unique_ptr<SSL_CTX>;
using scoped_X509_NAME = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>;
using scoped_PKEY_CTX  = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

class SslLRUList
{
private:
  struct SslData {
    std::queue<void *>       vconnQ;            ///< Current queue of connections waiting for cert
    std::unique_ptr<SSL_CTX> ctx;               ///< Context generated
    std::unique_ptr<X509>    cert;              ///< Cert generated
    std::string              commonName;        ///< SNI
    bool                     scheduled = false; ///< If a TASK thread has been scheduled to generate cert
                                                ///< The first thread might fail to do so, this flag will help reschedule
    bool wontdo = false;                        ///< if certs not on disk and dynamic gen is disabled
    /// Doubly Linked List pointers for LRU
    SslData *prev = nullptr;
    SslData *next = nullptr;

    SslData()  = default;
    ~SslData() = default;
  };

  using scoped_SslData = std::unique_ptr<SslLRUList::SslData>;

  // unordered_map is much faster in terms of insertion/lookup/removal
  // Although it uses more space than map, the time efficiency should be more important
  std::unordered_map<std::string, scoped_SslData> cnDataMap; ///< Map from CN to sslData
  TSMutex                                         list_mutex;

  int      size = 0;
  int      limit;
  SslData *head = nullptr;
  SslData *tail = nullptr;

public:
  SslLRUList(int in_limit = 4096) : limit(in_limit) { list_mutex = TSMutexCreate(); }

  ~SslLRUList() { TSMutexDestroy(list_mutex); }

  // Returns valid ptr to SSL_CTX if successful lookup
  //         nullptr if not found and create SslData in the map
  SSL_CTX *
  lookup_and_create(const char *servername, void *edata, bool &wontdo)
  {
    SslData         *ssl_data        = nullptr;
    scoped_SslData   scoped_ssl_data = nullptr;
    SSL_CTX         *ref_ctx         = nullptr;
    std::string      commonName(servername);
    TSMutexLockGuard lock(list_mutex);
    auto             dataItr = cnDataMap.find(commonName);
    /// If such a context exists in dict
    if (dataItr != cnDataMap.end()) {
      /// Reuse context if already built, self queued if not
      if ((ssl_data = dataItr->second.get())->wontdo) {
        wontdo = true;
      } else if (ssl_data->ctx) {
        ref_ctx = ssl_data->ctx.get();
      } else {
        ssl_data->vconnQ.push(edata);
      }
    } else {
      /// Add a new ssl_data to dict if not exist
      scoped_ssl_data.reset(new SslData);
      ssl_data             = scoped_ssl_data.get();
      ssl_data->commonName = std::move(commonName);
      ssl_data->vconnQ.push(edata);

      cnDataMap[ssl_data->commonName] = std::move(scoped_ssl_data);
    }
    // With a valid sslData pointer
    if (ssl_data != nullptr) {
      // Add to the list and set scheduled flag
      prepend(ssl_data);
      if (ref_ctx == nullptr || !ssl_data->scheduled) {
        ssl_data->scheduled = true;
      }
    }
    return ref_ctx;
  }

  // Setup ssldata 1) ctx 2) cert 3) swapping queue
  // Ownership of unique pointers are transferred into this function
  // Then if the entry is found, the ownership is further transferred to the entry
  // if not, the objects are destroyed here. (As per design, this is caused by LRU management deleting oldest entry)
  void
  setup_data_ctx(const std::string &commonName, std::queue<void *> &localQ, std::unique_ptr<SSL_CTX> ctx,
                 std::unique_ptr<X509> cert, const bool &wontdo)
  {
    TSMutexLock(list_mutex);
    auto iter = cnDataMap.find(commonName);
    if (iter != cnDataMap.end()) {
      std::swap(localQ, iter->second->vconnQ);
      iter->second->ctx    = std::move(ctx);
      iter->second->cert   = std::move(cert); ///< We might not need cert, can be easily removed
      iter->second->wontdo = wontdo;
    }
    TSMutexUnlock(list_mutex);
  }

  // Prepend to the LRU list
  void
  prepend(SslData *data)
  {
    TSAssert(data != nullptr);
    TSMutexLock(list_mutex);
    std::unique_ptr<SslData> local = nullptr;
    // If data is the most recent node in the list,
    // we leave it unchanged.
    if (head != data) {
      // Remove data from the list (does size decrement)
      remove_from_list(data);

      // Prepend to head
      data->prev = nullptr;
      data->next = head;
      if (data->next != nullptr) {
        data->next->prev = data;
      }
      head = data;
      if (tail == nullptr) {
        tail = data;
      }

      // Remove oldest node if size exceeds limit
      if (++size > limit) {
        Dbg(dbg_ctl, "%s: removing '%s'", __func__, tail->commonName.c_str());
        auto iter = cnDataMap.find(tail->commonName);
        if (iter != cnDataMap.end()) {
          local = std::move(iter->second); // copy ownership
          cnDataMap.erase(iter);
        }
        if ((tail = tail->prev) != nullptr) {
          tail->next = nullptr;
        }
        size -= 1;
      }
    }
    Dbg(dbg_ctl, "%s: prepending '%s' to LRU ... list size: %d, map size: %d", __func__, data->commonName.c_str(), size,
        static_cast<int>(cnDataMap.size()));

    TSMutexUnlock(list_mutex);
  }

  // Remove list node
  void
  remove_from_list(SslData *data)
  {
    TSMutexLock(list_mutex);
    // If data and list are both valid
    if (data != nullptr) {
      // If data is linked in list
      if (data->prev != nullptr || data->next != nullptr || head == data) {
        if (data->prev != nullptr) {
          data->prev->next = data->next;
        }
        if (data->next != nullptr) {
          data->next->prev = data->prev;
        }
        if (head == data) {
          head = data->next;
        }
        if (tail == data) {
          tail = data->prev;
        }
        data->prev  = nullptr;
        data->next  = nullptr;
        size       -= 1;
      }
    }
    TSMutexUnlock(list_mutex);
  }

  SslData *
  get_newest()
  {
    TSMutexLockGuard lock(list_mutex);
    SslData         *ret = head;
    return ret;
  }

  SslData *
  get_oldest()
  {
    TSMutexLockGuard lock(list_mutex);
    SslData         *ret = tail;
    return ret;
  }

  int
  get_size()
  {
    TSMutexLockGuard lock(list_mutex);
    int              ret = size;
    return ret;
  }

  /** Take the connections waiting for a certificate that could not be generated.
   *
   * The entry stays usable, so the next connection for @a commonName tries again.
   *
   * @param[in] commonName The SNI the connections are waiting for.
   * @return The waiting connections, which the caller must reenable.
   */
  std::queue<void *>
  take_waiting(const std::string &commonName)
  {
    std::queue<void *> waiting;
    TSMutexLockGuard   lock(list_mutex);

    if (auto iter = cnDataMap.find(commonName); iter != cnDataMap.end()) {
      std::swap(waiting, iter->second->vconnQ);
      iter->second->scheduled = false;
    }
    return waiting;
  }
};

// Flag for dynamic cert generation
static bool sign_enabled = false;

// Trusted CA private key and cert
static scoped_X509     ca_cert_scoped;
static scoped_EVP_PKEY ca_pkey_scoped;

/** Key pair certified by every certificate the plugin serves.
 *
 * Keeping it separate from the CA key means TLS handshakes never perform
 * private key operations with the CA key, so a flaw in handshake processing
 * cannot be used to sign with it.
 */
static scoped_EVP_PKEY leaf_pkey_scoped;

/** File, relative to the certificate store root, holding the leaf key pair.
 *
 * Certificates in the store are issued for this key, so it persists across
 * restarts. Certificates sit in subdirectories, so this name cannot collide
 * with one.
 */
static constexpr std::string_view LEAF_KEY_FILENAME = "certifier-leaf.key";

static int          ca_serial;    ///< serial number
static std::fstream serial_file;  ///< serial number file
static TSMutex      serial_mutex; ///< serial number mutex

// Management Object
static std::unique_ptr<SslLRUList> ssl_list = nullptr;
static std::string                 store_path;

/** Maximum textual DNS name length without a root dot. */
static constexpr std::string_view::size_type MAX_DNS_NAME_LEN = 253;
/** Extension appended when a generated certificate is cached on disk. */
static constexpr std::string_view CERT_FILENAME_EXTENSION = ".crt";
/** Maximum SNI length that keeps the generated cache filename within @c NAME_MAX. */
static constexpr std::string_view::size_type MAX_CERT_STORE_SERVERNAME_LEN =
  std::min<std::string_view::size_type>(MAX_DNS_NAME_LEN, NAME_MAX - CERT_FILENAME_EXTENSION.size());

/**
 * Determine whether @a servername can safely key the certificate store.
 *
 * The certifier plugin uses the SNI both as a certificate subject name and as
 * the base name for a generated @c .crt file under the configured store. This
 * helper accepts the hostname-like names the plugin can store without path
 * interpretation while rejecting empty, oversized, or separator-bearing inputs
 * before they reach file APIs.
 *
 * @param[in] servername The SNI value from the TLS handshake.
 * @return @c true if @a servername is suitable for certificate storage.
 */
static bool
is_servername_storage_safe(std::string_view servername)
{
  if (servername.empty() || servername.size() > MAX_CERT_STORE_SERVERNAME_LEN) {
    return false;
  }

  return std::all_of(servername.begin(), servername.end(), [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
  });
}

/**
 * Local helper function that adds a Subject Alternative Name field into a
 * certificate.
 *
 * @param[out] cert
 * @param[in] dnsName
 */
static void
addSANExtToCert(X509 *cert, std::string_view dnsName)
{
  Dbg(dbg_ctl, "Adding SAN extension to the cert");
  GENERAL_NAMES  *generalNames = sk_GENERAL_NAME_new_null();
  GENERAL_NAME   *generalName  = GENERAL_NAME_new();
  ASN1_IA5STRING *ia5          = ASN1_IA5STRING_new();
  ASN1_STRING_set(ia5, dnsName.data(), dnsName.length());
  // generalName owns ia5 after this call
  GENERAL_NAME_set0_value(generalName, GEN_DNS, ia5);
  sk_GENERAL_NAME_push(generalNames, generalName);
  X509_add1_ext_i2d(cert, NID_subject_alt_name, generalNames, 0, X509V3_ADD_DEFAULT);
  sk_GENERAL_NAME_pop_free(generalNames, GENERAL_NAME_free);
}

/** Choose the digest for certificate signatures made with @a pkey.
 *
 * @param[in] pkey The CA private key.
 * @return SHA-256 for key types that sign a digest, or @c nullptr for the ones, such as Ed25519 and ML-DSA, that sign
 * the message itself and reject a digest.
 */
static const EVP_MD *
get_signing_digest(const EVP_PKEY *pkey)
{
  switch (EVP_PKEY_id(pkey)) {
  case EVP_PKEY_RSA:
  case EVP_PKEY_RSA_PSS:
  case EVP_PKEY_DSA:
  case EVP_PKEY_EC:
    return EVP_sha256();
  default:
    return nullptr;
  }
}

/// Local helper function that generates a X509 certificate based on SNI
static scoped_X509
mkcrt(const std::string &commonName, int serial)
{
  scoped_X509 cert;

  cert.reset(X509_new());

  // Set X509V3
  if (X509_set_version(cert.get(), 2) == 0) {
    TSError("[%s] %s: failed to set X509V3", PLUGIN_NAME, __func__);
    return nullptr;
  }

  // Set serial number
  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial);

  // Set issuer from CA cert
  if (X509_set_issuer_name(cert.get(), X509_get_subject_name(ca_cert_scoped.get())) == 0) {
    TSError("[%s] %s: failed to set certificate issuer", PLUGIN_NAME, __func__);
    return nullptr;
  }

  // Set certificate time
  X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
  X509_gmtime_adj(X509_get_notAfter(cert.get()), static_cast<long>(3650) * 24 * 3600);

  // Get handle to subject name
  scoped_X509_NAME n{X509_NAME_dup(X509_get_subject_name(cert.get())), X509_NAME_free};
  if (n == nullptr) {
    TSError("[%s] %s: failed to duplicate certificate subject", PLUGIN_NAME, __func__);
    return nullptr;
  }
  // Set common name field
  if (X509_NAME_add_entry_by_txt(n.get(), "CN", MBSTRING_ASC, (unsigned char *)commonName.c_str(), -1, -1, 0) != 1) {
    TSError("[%s] %s: failed to add certificate subject CN", PLUGIN_NAME, __func__);
    return nullptr;
  }
  if (X509_set_subject_name(cert.get(), n.get()) != 1) {
    TSError("[%s] %s: failed to set certificate subject", PLUGIN_NAME, __func__);
    return nullptr;
  }

  if (X509_set_pubkey(cert.get(), leaf_pkey_scoped.get()) == 0) {
    TSError("[%s] %s: failed to set certificate public key", PLUGIN_NAME, __func__);
    return nullptr;
  }

  // Add the Subject Alternative Name (SAN) extension
  addSANExtToCert(cert.get(), commonName);

  // Sign the certificate
  if (X509_sign(cert.get(), ca_pkey_scoped.get(), get_signing_digest(ca_pkey_scoped.get())) <= 0) {
    TSError("[%s] %s: failed to sign certificate for '%s'", PLUGIN_NAME, __func__, commonName.c_str());
    ERR_clear_error();
    return nullptr;
  }

  return cert;
}

/// Generate a new P-256 key pair for the leaf certificates, or @c nullptr on failure.
static scoped_EVP_PKEY
generate_leaf_key()
{
  scoped_PKEY_CTX pctx{EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free};
  EVP_PKEY       *pkey = nullptr;

  if (pctx == nullptr || EVP_PKEY_keygen_init(pctx.get()) != 1 ||
      EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx.get(), NID_X9_62_prime256v1) != 1 || EVP_PKEY_keygen(pctx.get(), &pkey) != 1) {
    return nullptr;
  }
  return scoped_EVP_PKEY{pkey};
}

/** Read the leaf key pair stored at @a path.
 *
 * @param[in] path The leaf key file in the certificate store.
 * @param[out] is_missing Set to @c true if @a path does not exist, which is not an error.
 * @return The leaf key pair, or @c nullptr if it is missing or cannot be read.
 */
static scoped_EVP_PKEY
load_leaf_key(const std::string &path, bool &is_missing)
{
  is_missing = false;
  FILE *fp   = fopen(path.c_str(), "r");
  if (fp == nullptr) {
    if (errno == ENOENT) {
      is_missing = true;
    } else {
      TSError("[%s] failed to open leaf key '%s': %s", PLUGIN_NAME, path.c_str(), strerror(errno));
    }
    return nullptr;
  }

  scoped_EVP_PKEY pkey{PEM_read_PrivateKey(fp, nullptr, nullptr, nullptr)};

  fclose(fp);
  if (pkey == nullptr) {
    TSError("[%s] failed to parse leaf key '%s'", PLUGIN_NAME, path.c_str());
  } else {
    Dbg(dbg_ctl, "loaded leaf key from '%s'", path.c_str());
  }
  return pkey;
}

/** Store @a pkey at @a path without ever exposing a partial file there.
 *
 * The key is written and synced to an owner-only temporary file which is then
 * linked into place, so an interrupted start leaves either no key file or a
 * complete one. Linking fails rather than replace a key that another process
 * published first.
 *
 * @param[in] path The leaf key file in the certificate store.
 * @param[in] pkey The key pair to store.
 * @return Zero once @a path holds @a pkey and is synced to disk, otherwise the errno of the failure, which is
 * @c EEXIST if @a path already existed.
 */
static int
publish_leaf_key(const std::string &path, EVP_PKEY *pkey)
{
  // Processes in other containers or on other hosts may share the store and have the same process ID, so each
  // publisher needs a name that mkstemp guarantees no one else holds.
  std::string tmp_path = path + ".tmp.XXXXXX";
  int         fd       = mkstemp(tmp_path.data());

  if (fd == -1) {
    return errno;
  }
  FILE *fp = fdopen(fd, "w");
  if (fp == nullptr) {
    int const error = errno;

    close(fd);
    unlink(tmp_path.c_str());
    return error;
  }

  errno = 0;
  bool const was_written =
    PEM_write_PrivateKey(fp, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1 && fflush(fp) == 0 && fsync(fileno(fp)) == 0;
  int error = was_written ? 0 : (errno != 0 ? errno : EIO);

  if (fclose(fp) != 0 && error == 0) {
    error = errno;
  }
  if (error == 0 && link(tmp_path.c_str(), path.c_str()) != 0) {
    error = errno;
  }
  unlink(tmp_path.c_str());
  if (error != 0) {
    return error;
  }

  // The new directory entry must also reach the disk for the key to survive a crash, since certificates cached under
  // this key are unusable without it.
  int dir_fd = open(store_path.c_str(), O_RDONLY | O_DIRECTORY);

  if (dir_fd == -1) {
    return errno;
  }
  error = fsync(dir_fd) == 0 ? 0 : errno;
  close(dir_fd);
  return error;
}

/** Load the leaf key pair from @a path, creating it there if it does not exist.
 *
 * @param[in] path The leaf key file in the certificate store.
 * @return The leaf key pair, or @c nullptr if it could be neither loaded nor created.
 */
static scoped_EVP_PKEY
load_or_create_leaf_key(const std::string &path)
{
  bool            is_missing = false;
  scoped_EVP_PKEY pkey       = load_leaf_key(path, is_missing);

  if (pkey != nullptr || !is_missing) {
    return pkey;
  }

  pkey = generate_leaf_key();
  if (pkey == nullptr) {
    TSError("[%s] failed to generate leaf key", PLUGIN_NAME);
    return nullptr;
  }

  if (int const error = publish_leaf_key(path, pkey.get()); error == EEXIST) {
    // Another process stored a key first. Certificates in the store are issued for that one, so it must be used.
    return load_leaf_key(path, is_missing);
  } else if (error != 0) {
    TSError("[%s] failed to store leaf key '%s': %s", PLUGIN_NAME, path.c_str(), strerror(error));
    return nullptr;
  }
  Dbg(dbg_ctl, "created leaf key '%s'", path.c_str());
  return pkey;
}

/** Let the connections waiting for @a commonName continue without a generated certificate.
 *
 * @param[in] commonName The SNI for which no certificate could be generated.
 */
static void
reenable_waiting(const std::string &commonName)
{
  std::queue<void *> waiting = ssl_list->take_waiting(commonName);

  while (!waiting.empty()) {
    TSVConn ssl_vc = reinterpret_cast<TSVConn>(waiting.front());
    waiting.pop();
    TSVConnReenable(ssl_vc);
  }
}

static int
shadow_cert_generator(TSCont contp, TSEvent /* event ATS_UNUSED */, void * /* edata ATS_UNUSED */)
{
  const char *servername = reinterpret_cast<const char *>(TSContDataGet(contp));
  std::string commonName(servername);

  std::queue<void *> localQ;
  SSL_CTX           *ref_ctx;
  scoped_SSL_CTX     ctx;
  scoped_X509        cert;

  /// Calculate hash and path, try certs on disk first
  unsigned char digest[MD5_DIGEST_LENGTH];
  MD5(reinterpret_cast<unsigned char const *>(commonName.data()), commonName.length(), digest);
  char md5String[5];
  snprintf(md5String, sizeof(md5String), "%02hhx%02hhx", digest[0], digest[1]);
  std::string path          = store_path + "/" + std::string(md5String, 3);
  std::string cert_filename = path + '/' + commonName + ".crt";

  struct stat st;
  FILE       *fp = nullptr;
  /// If directory doesn't exist, create one
  if (stat(path.c_str(), &st) == -1) {
    // Without the directory a newly signed certificate is still served, but it cannot be saved.
    if (mkdir(path.c_str(), 0755) == -1 && errno != EEXIST) {
      Dbg(dbg_ctl, "%s: error creating directory %s: %s", __func__, path.c_str(), strerror(errno));
    }
  } else {
    /// Try open the file if directory exists
    fp = fopen(cert_filename.c_str(), "rt");
  }
  Dbg(dbg_ctl, "%s: cert file is expected at %s", __func__, cert_filename.c_str());
  /// If cert file exists and is readable
  if (fp != nullptr) {
    cert.reset(PEM_read_X509(fp, nullptr, nullptr, nullptr));
    fclose(fp);

    if (cert == nullptr) {
      /// Problem with cert file / openssl read
      TSError("[%s] %s: failed o load certificate from '%s'", PLUGIN_NAME, __func__, cert_filename.c_str());
    } else if (X509_check_private_key(cert.get(), leaf_pkey_scoped.get()) != 1) {
      // The handshake must be completed with the leaf key, so a certificate issued for any other key is unusable.
      Dbg(dbg_ctl, "%s: certificate in '%s' does not match the leaf key", __func__, cert_filename.c_str());
      ERR_clear_error();
      cert.reset();
    } else {
      Dbg(dbg_ctl, "%s: loaded certificate from '%s'", __func__, cert_filename.c_str());
    }
  }

  /// No valid certs available from disk, create one and write to file
  if (cert == nullptr) {
    if (!sign_enabled) {
      Dbg(dbg_ctl, "%s: no certs found and dynamic generation disabled; marked as wontdo", __func__);
      // There won't be certs available. Mark this servername as wontdo
      // Pass on as if plugin doesn't exist
      ssl_list->setup_data_ctx(commonName, localQ, nullptr, nullptr, true);
      while (!localQ.empty()) {
        // Dbg(dbg_ctl, "\tClearing the queue size %lu", localQ.size());
        TSVConn ssl_vc = reinterpret_cast<TSVConn>(localQ.front());
        localQ.pop();
        TSVConnReenable(ssl_vc);
      }
      TSContDestroy(contp);
      return TS_SUCCESS;
    }
    Dbg(dbg_ctl, "%s: creating shadow certs", __func__);

    /// Get serial number
    TSMutexLock(serial_mutex);
    int serial = ca_serial++;

    /// Write to serial file with lock held
    if (serial_file) {
      serial_file.seekp(0, serial_file.beg); ///< Reset to beginning fo file
      serial_file << serial << "\n";
    }

    TSMutexUnlock(serial_mutex);

    /// Create cert
    cert = mkcrt(commonName, serial);
    if (cert == nullptr) {
      Dbg(dbg_ctl, "%s: cert generation failed", __func__);
      TSContDestroy(contp);
      reenable_waiting(commonName);
      return TS_ERROR;
    }

    /// Write certs to file
    if ((fp = fopen(cert_filename.c_str(), "w+")) == nullptr) {
      Dbg(dbg_ctl, "%s: error opening file: %s", __func__, strerror(errno));
    } else {
      if (!PEM_write_X509(fp, cert.get())) {
        Dbg(dbg_ctl, "%s: error writing cert to disk", __func__);
      }
      fclose(fp);
    }
  }

  /// Create SSL context based on cert
  ref_ctx = SSL_CTX_new(SSLv23_server_method());
  ctx.reset(ref_ctx);

  if (SSL_CTX_use_certificate(ref_ctx, cert.get()) < 1) {
    TSError("[%s] %s: failed to use certificate in SSL_CTX", PLUGIN_NAME, __func__);
    TSContDestroy(contp);
    reenable_waiting(commonName);
    return TS_ERROR;
  }
  if (SSL_CTX_use_PrivateKey(ref_ctx, leaf_pkey_scoped.get()) < 1) {
    TSError("[%s] %s: failed to use private key in SSL_CTX", PLUGIN_NAME, __func__);
    TSContDestroy(contp);
    reenable_waiting(commonName);
    return TS_ERROR;
  }
  Dbg(dbg_ctl, "%s: cert and context ready, clearing the queue", __func__);
  ssl_list->setup_data_ctx(commonName, localQ, std::move(ctx), std::move(cert), false);

  /// Clear the queue by setting context for each and reenable them
  while (!localQ.empty()) {
    Dbg(dbg_ctl, "%s: clearing the queue size %lu", __func__, localQ.size());
    TSVConn ssl_vc = reinterpret_cast<TSVConn>(localQ.front());
    localQ.pop();
    TSSslConnection sslobj = TSVConnSslConnectionGet(ssl_vc);
    SSL            *ssl    = reinterpret_cast<SSL *>(sslobj);
    SSL_set_SSL_CTX(ssl, ref_ctx);
    TSVConnReenable(ssl_vc);
  }

  TSContDestroy(contp);
  return TS_SUCCESS;
}

/// Callback at TS_SSL_CERT_HOOK, generate/look up shadow certificates based on SNI/FQDN
static int
cert_retriever(TSCont /* contp ATS_UNUSED */, TSEvent /* event ATS_UNUSED */, void *edata)
{
  TSVConn         ssl_vc     = reinterpret_cast<TSVConn>(edata);
  TSSslConnection sslobj     = TSVConnSslConnectionGet(ssl_vc);
  SSL            *ssl        = reinterpret_cast<SSL *>(sslobj);
  const char     *servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  SSL_CTX        *ref_ctx    = nullptr;

  if (servername == nullptr) {
    Dbg(dbg_ctl, "%s: no SNI available; using default certificate", __func__);
    TSVConnReenable(ssl_vc);
    return TS_SUCCESS;
  }

  if (!is_servername_storage_safe(servername)) {
    Dbg(dbg_ctl, "%s: rejecting unsafe SNI for certificate storage", __func__);
    TSVConnReenable(ssl_vc);
    return TS_SUCCESS;
  }

  bool wontdo = false;
  ref_ctx     = ssl_list->lookup_and_create(servername, edata, wontdo);

  if (wontdo) {
    Dbg(dbg_ctl, "%s: won't generate cert for %s", __func__, servername);
    TSVConnReenable(ssl_vc);
    return TS_SUCCESS;
  }

  if (ref_ctx) {
    // Use existing context.
    Dbg(dbg_ctl, "%s: reusing existing cert and context for %s", __func__, servername);
    SSL_set_SSL_CTX(ssl, ref_ctx);
    TSVConnReenable(ssl_vc);
    return TS_SUCCESS;
  }

  // If no existing context, schedule TASK thread to generate.
  Dbg(dbg_ctl, "%s: scheduling thread to generate/retrieve cert for %s", __func__, servername);
  TSCont schedule_cont = TSContCreate(shadow_cert_generator, TSMutexCreate());
  TSContDataSet(schedule_cont, const_cast<char *>(servername));
  TSContScheduleOnPool(schedule_cont, 0, TS_THREAD_POOL_TASK);

  return TS_SUCCESS;
}

void
TSPluginInit(int argc, const char *argv[])
{
  Dbg(dbg_ctl, "initializing plugin");
  // Initialization data and callback
  TSPluginRegistrationInfo info;
  TSCont                   cb_shadow = nullptr;
  info.plugin_name                   = "certifier";
  info.vendor_name                   = "Apache Software Foundation";
  info.support_email                 = "dev@trafficserver.apache.org";

  const char *key    = nullptr;
  const char *cert   = nullptr;
  const char *serial = nullptr;

  // Read options from plugin.config
  static const struct option longopts[] = {
    {"sign-cert",   required_argument, nullptr, 'c'},
    {"sign-key",    required_argument, nullptr, 'k'},
    {"sign-serial", required_argument, nullptr, 'r'},
    {"max",         required_argument, nullptr, 'm'},
    {"store",       required_argument, nullptr, 's'},
    {nullptr,       no_argument,       nullptr, 0  }
  };

  int opt = 0;
  while (opt >= 0) {
    opt = getopt_long(argc, const_cast<char *const *>(argv), "c:k:r:m:s:", longopts, nullptr);
    switch (opt) {
    case 'c': {
      cert = optarg;
      break;
    }
    case 'k': {
      key = optarg;
      break;
    }
    case 'r': {
      serial = optarg;
      break;
    }
    case 'm': {
      ssl_list.reset(new SslLRUList(static_cast<int>(std::strtol(optarg, nullptr, 0))));
      break;
    }
    case 's': {
      store_path = std::string(optarg);
      break;
    }
    case -1:
    case '?':
      break;
    default:
      Dbg(dbg_ctl, "unexpected options");
      TSError("[%s] unexpected options error", PLUGIN_NAME);
      return;
    }
  }

  // Register plugin and create callback
  if (TSPluginRegister(&info) != TS_SUCCESS) {
    TSError("[%s] unable to initialize plugin (disabled): failed to register plugin", PLUGIN_NAME);
    return;
  }

  if ((cb_shadow = TSContCreate(cert_retriever, nullptr)) == nullptr) {
    TSError("[%s] unable to initialize plugin (disabled): failed to create shadow cert cb", PLUGIN_NAME);
    return;
  }

  if (store_path.empty()) {
    TSError("[%s] unable to initialize plugin (disabled): --store is required", PLUGIN_NAME);
    return;
  }
  leaf_pkey_scoped = load_or_create_leaf_key(store_path + '/' + std::string(LEAF_KEY_FILENAME));
  if (leaf_pkey_scoped == nullptr) {
    TSError("[%s] unable to initialize plugin (disabled): no leaf key", PLUGIN_NAME);
    return;
  }

  if (cert && key && serial) {
    sign_enabled = true;

    // Dynamic cert generation enabled. Initialize CA key, cert and serial
    // To comply to openssl, key and cert file are opened as FILE*
    FILE *fp = nullptr;
    if ((fp = fopen(cert, "r")) == nullptr) {
      Dbg(dbg_ctl, "fopen() error is %d: %s for %s", errno, strerror(errno), cert);
      TSError("[%s] unable to initialize plugin: failed to open CA certificate '%s'", PLUGIN_NAME, cert);
      return;
    }
    ca_cert_scoped.reset(PEM_read_X509(fp, nullptr, nullptr, nullptr));
    fclose(fp);

    if ((fp = fopen(key, "r")) == nullptr) {
      Dbg(dbg_ctl, "fopen() error is %d: %s for %s", errno, strerror(errno), key);
      TSError("[%s] unable to initialize plugin: failed to open CA key '%s'", PLUGIN_NAME, key);
      return;
    }
    ca_pkey_scoped.reset(PEM_read_PrivateKey(fp, nullptr, nullptr, nullptr));
    fclose(fp);

    if (ca_pkey_scoped == nullptr || ca_cert_scoped == nullptr) {
      Dbg(dbg_ctl, "PEM_read failed to read %s %s", ca_pkey_scoped ? "" : "pkey", ca_cert_scoped ? "" : "cert");
      TSError("[%s] unable to initialize plugin: failed to parse ca key or certificate", PLUGIN_NAME);
      return;
    }

    // Read serial file
    serial_file.open(serial, std::fstream::in | std::fstream::out);
    if (!serial_file.is_open()) {
      Dbg(dbg_ctl, "failed to open serial file '%s'", serial);
      TSError("[%s] unable to initialize plugin: failed to open serial file '%s'", PLUGIN_NAME, serial);
      return;
    }
    /// Initialize mutex and serial number
    serial_mutex = TSMutexCreate();
    ca_serial    = 0;

    serial_file.seekg(0, serial_file.beg);
    serial_file >> ca_serial;
    if (serial_file.bad() || serial_file.fail()) {
      ca_serial = 0;
    }
  }

  Dbg(dbg_ctl, "dynamic certificate generation %s", sign_enabled ? "enabled" : "disabled");

  /// Add global hooks
  TSHttpHookAdd(TS_SSL_CERT_HOOK, cb_shadow);

  return;
}
