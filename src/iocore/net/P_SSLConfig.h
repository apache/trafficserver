/** @file

  A brief file description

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

/*************************** -*- Mod: C++ -*- ******************************
  P_SSLConfig.h
   Created On      : 07/20/2000

   Description:
   SSL Configurations
 ****************************************************************************/
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "P_SSLSecret.h"
#include "SSLSessionCache.h"
#include "iocore/eventsystem/ConfigProcessor.h"
#include "iocore/net/SSLTypes.h"
#include "iocore/net/TLSBasicSupport.h"
#include "iocore/net/YamlSNIConfig.h"
#include "mgmt/config/ConfigContext.h"
#include "tscore/Ptr.h"

#include <openssl/rand.h>
#include <atomic>

struct ClientTrust;
struct SSLCertLookup;
struct ssl_ticket_key_block;

/////////////////////////////////////////////////////////////
//
// struct SSLConfigParams
//
// configuration parameters as they appear in the global
// configuration file.
/////////////////////////////////////////////////////////////

using init_ssl_ctx_func  = void (*)(void *, bool);
using load_ssl_file_func = void (*)(const char *);

struct SSLConfigParams : public ConfigInfo {
  SSLConfigParams();
  ~SSLConfigParams() override;

  char *serverCertPathOnly;
  char *serverCertChainFilename;
  char *serverKeyPathOnly;
  char *serverCACertFilename;

  /** Digest of the trust anchors in proxy.config.ssl.CA.cert.filename, for the session id
      context that scopes session resumption. Held here rather than process-wide so that the
      handshake path reads it through the same scoped_config it already acquires, and so that it
      is replaced with the configuration it describes. SSLConfig is always reconfigured before
      SSLCertificateConfig, so it cannot go stale against the certificate contexts.
   */
  std::optional<TLSBasicSupport::VerifyScopeDigest> clientCADigest;
  bool                                              clientCADigestFailed = false;
  char                                             *serverCACertPath;
  char                                             *configFilePath;
  char                                             *dhparamsFile;
  char                                             *cipherSuite;
  char                                             *client_cipherSuite;
  int                                               configExitOnLoadError;
  int    configPartialReload; ///< When 1, commit a partial SSLCertLookup on reload even if some certs failed.
  int    configLoadConcurrency;
  int    clientCertLevel;
  int    verify_depth;
  int    ssl_origin_session_cache{0};
  int    ssl_origin_session_cache_size{0};
  size_t ssl_origin_session_max_size{0};

  /// Paths of the RFC 9934 ECH key files from proxy.config.ssl.server.ech.filename, current key first.
  std::vector<std::string> echKeyPaths;

  char                   *clientCertPath;
  char                   *clientCertPathOnly;
  char                   *clientKeyPath;
  char                   *clientKeyPathOnly;
  char                   *clientCACertFilename;
  char                   *clientCACertPath;
  int                     clientCertExitOnLoadError = 0;
  YamlSNIConfig::Policy   verifyServerPolicy;
  YamlSNIConfig::Property verifyServerProperties;
  int                     client_verify_depth;
  long                    ssl_ctx_options;
  long                    ssl_client_ctx_options;

  /// The trust a connection gets when no sni.yaml verify_client action names its own: the raw public
  /// keys proxy.config.ssl.CA.rpk.filename names. Null if that is unset or could not be loaded.
  Ptr<ClientTrust> serverClientTrust;
  /// The raw public keys a next hop is trusted to present when its sni.yaml entry names none, from
  /// proxy.config.ssl.client.CA.rpk.filename; nullptr if that is unset or could not be loaded.
  std::shared_ptr<const SSLRPKUtils::TrustedKeySet> clientRPKCA;
  /// Identifies clientRPKCA in the origin session cache key.
  std::string clientRPKCADigest;

  unsigned char alpn_protocols_array[MAX_ALPN_STRING] = {};
  int           alpn_protocols_array_size             = 0;

  char *server_cert_compression_algorithms;
  bool  server_cert_compression_cache = true;
  char *client_cert_compression_algorithms;

  char *server_tls13_cipher_suites;
  char *client_tls13_cipher_suites;
  char *server_groups_list;
  char *client_groups_list;
  // -1, the records default, sets no bound for that end of the side's TLS version range. While either end of a side
  // is -1, initialize() also applies that side's deprecated TLSv1* switches, which by default turn off TLS 1.0 and 1.1.
  int server_tls_ver_min = -1;
  int server_tls_ver_max = -1;
  int client_tls_ver_min = -1;
  int client_tls_ver_max = -1;

  char *keylog_file;

  static bool ssl_ktls_enabled;

  static uint32_t server_max_early_data;
  static uint32_t server_recv_max_early_data;
  static bool     server_allow_early_data_params;

  static int  ssl_maxrecord;
  static int  ssl_misc_max_iobuffer_size_index;
  static bool ssl_allow_client_renegotiation;

  static bool  ssl_ocsp_enabled;
  static int   ssl_ocsp_cache_timeout;
  static bool  ssl_ocsp_request_mode;
  static int   ssl_ocsp_request_timeout;
  static int   ssl_ocsp_update_period;
  static int   ssl_handshake_timeout_in;
  char        *ssl_ocsp_response_path_only;
  static char *ssl_ocsp_user_agent;

  static int    origin_session_cache;
  static size_t origin_session_cache_size;
  static size_t origin_session_max_size;

  /** Bounds on the ASN.1 form of a cached origin session, in bytes, for
   * proxy.config.ssl.origin_session_cache.max_session_size.
   *
   * A serialized session carries the peer certificate and the session ticket, so a large
   * origin certificate -- or any mutual-TLS origin, whose ticket has to encode the client
   * certificate to resume the authenticated session -- exceeds the 4096 this was fixed at
   * before it became configurable.  That 4096 is the floor, so no setting caches less than
   * Traffic Server always did.  The ceiling keeps SSLSessionDup()'s serialization buffer,
   * which is sized from the session, within the event thread stack.
   */
  static constexpr size_t ORIGIN_SESSION_MAX_SIZE_DEFAULT = 8192;
  static constexpr size_t ORIGIN_SESSION_MAX_SIZE_MIN     = 4096;
  static constexpr size_t ORIGIN_SESSION_MAX_SIZE_MAX     = 65536;

  static swoc::IPRangeSet *proxy_protocol_ip_addrs;

  static init_ssl_ctx_func  init_ssl_ctx_cb;
  static load_ssl_file_func load_ssl_file_cb;

  static int   async_handshake_enabled;
  static char *engine_conf_file;

  shared_SSL_CTX client_ctx;

  // Client contexts are held by 2-level map:
  // The first level maps from CA bundle file&path to next level map;
  // The second level maps from the resolved certificate path to the actual SSL_CTX;
  // The second level map owns the client SSL_CTX objects and is responsible for cleaning them up
  using CTX_MAP = std::unordered_map<std::string, shared_SSL_CTX>;
  mutable std::unordered_map<std::string, CTX_MAP> top_level_ctx_map;
  mutable ink_mutex                                ctxMapLock;

  mutable SSLSecret secrets;

  shared_SSL_CTX getClientSSL_CTX() const;
  shared_SSL_CTX getCTX(const std::string &client_cert, const std::string &key_file, const char *ca_bundle_file,
                        const char *ca_bundle_path) const;
  shared_SSL_CTX getCTX(const char *client_cert, const char *key_file, const char *ca_bundle_file,
                        const char *ca_bundle_path) const;
  void           updateCTX(const std::string &secret_string_name) const;

  void clearCTX(const std::string &client_cert) const;

  /// The raw public keys a transaction's proxy.config.ssl.client.CA.rpk.filename override names, with
  /// the digest that identifies them.
  struct OverrideRPK {
    std::shared_ptr<const SSLRPKUtils::TrustedKeySet> keys;
    std::string                                       digest;
  };

  /** @return the raw public keys the per-transaction override @a name names.

      A relative @a name is resolved against @a ca_path, the transaction's override of
      proxy.config.ssl.client.CA.cert.path, or against that record if @a ca_path is empty. The file is
      read the first time a transaction names it and kept for the life of this configuration, so the
      reference stays valid for as long as the configuration does. A file that cannot be loaded gives
      a set of nullptr, so no key is trusted through it, and it is not read again once that result is
      kept.
   */
  const OverrideRPK &getOverrideRPK(std::string_view name, std::string_view ca_path) const;

  /// Orders the override cache by (file name, CA path override), and finds entries by views of both,
  /// so a lookup builds no strings.
  struct OverrideRPKKeyLess {
    using is_transparent = void;
    using Key            = std::pair<std::string, std::string>;
    using View           = std::pair<std::string_view, std::string_view>;

    bool
    operator()(const Key &a, const Key &b) const
    {
      return a < b;
    }
    bool
    operator()(const Key &a, const View &b) const
    {
      return View{a.first, a.second} < b;
    }
    bool
    operator()(const View &a, const Key &b) const
    {
      return a < View{b.first, b.second};
    }
  };

  mutable std::map<std::pair<std::string, std::string>, OverrideRPK, OverrideRPKKeyLess> override_rpk_cache;
  mutable std::shared_mutex                                                              override_rpk_cache_lock;

  void cleanupCTXTable();

  void initialize(ConfigContext ctx = {});
  void cleanup();
  void reset();
  void SSLConfigInit(swoc::IPRangeSet *global);
  void SetServerPolicy(const char *);
  void SetServerPolicyProperties(const char *);

private:
  // c_str() of string passed to in-progess call to updateCTX().
  //
  mutable std::atomic<char const *> secret_for_updateCTX{nullptr};
};

/////////////////////////////////////////////////////////////
//
// class SSLConfig
//
/////////////////////////////////////////////////////////////

struct SSLConfig {
  static void             startup();
  static void             reconfigure(ConfigContext ctx = {});
  static SSLConfigParams *acquire();
  static SSLConfigParams *load_acquire();
  static void             release(SSLConfigParams *params);
  static void             load_release(SSLConfigParams *params);

  // These methods manipulate the double buffering of the configs
  // The "loading" version is only active during loading.  Once
  // it is fliped to the active by comit_config_id, it/ becomes the
  // version accessble to the rest of the system.
  static int  get_config_index();
  static int  get_loading_config_index();
  static void commit_config_id();
  /// The ConfigProcessor slot acquire() reads.
  static unsigned config_id();
  using scoped_config = ConfigProcessor::scoped_config<SSLConfig, SSLConfigParams>;

private:
  static int config_index;
  static int configids[2];
};

struct SSLCertificateConfig {
  static bool           startup();
  static bool           reconfigure(ConfigContext ctx = {});
  static SSLCertLookup *acquire();
  static void           release(SSLCertLookup *params);

  /// The ConfigProcessor slot acquire() reads.
  static unsigned config_id();
  using scoped_config = ConfigProcessor::scoped_config<SSLCertificateConfig, SSLCertLookup>;

private:
  static int configid;
};

struct SSLTicketParams : public ConfigInfo {
  ssl_ticket_key_block *default_global_keyblock = nullptr;
  time_t                load_time               = 0;
  char                 *ticket_key_filename     = nullptr;
  bool                  LoadTicket(bool &nochange, ConfigContext ctx = {});
  bool                  LoadTicketData(char *ticket_data, int ticket_data_len);
  void                  cleanup();

  ~SSLTicketParams() override { cleanup(); }
};

struct SSLTicketKeyConfig {
  static void startup();
  static bool reconfigure(ConfigContext ctx = {});
  static bool reconfigure_data(char *ticket_data, int ticket_data_len);

  static SSLTicketParams *
  acquire()
  {
    return static_cast<SSLTicketParams *>(configProcessor.get(configid));
  }

  static void
  release(SSLTicketParams *params)
  {
    if (configid > 0) {
      configProcessor.release(configid, params);
    }
  }

  /// The ConfigProcessor slot acquire() reads.
  static unsigned
  config_id()
  {
    return configid;
  }
  using scoped_config = ConfigProcessor::scoped_config<SSLTicketKeyConfig, SSLTicketParams>;

private:
  static int configid;
};

extern SSLOriginSessionCache *origin_sess_cache;
