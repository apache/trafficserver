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

#pragma once

#include "iocore/eventsystem/ConfigProcessor.h"
#include "iocore/net/SSLTypes.h"
#include "records/RecCore.h"
#include "tsutil/Bravo.h"
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>

#include <set>
#include <openssl/ssl.h>
#include <unordered_map>
#include <utility>

struct SSLConfigParams;
struct SSLContextStorage;

/** Special things to do instead of use a context.
    In general an option will be associated with a @c nullptr context because
    the context is not used.
*/
enum class SSLCertContextOption {
  OPT_NONE,  ///< Nothing special. Implies valid context.
  OPT_TUNNEL ///< Just tunnel, don't terminate.
};

/**
   @brief Gather user provided settings from ssl_multicert.yaml in to this single struct
 */
struct SSLMultiCertConfigParams {
  SSLMultiCertConfigParams() : opt(SSLCertContextOption::OPT_NONE)
  {
    session_ticket_enabled = RecGetRecordInt("proxy.config.ssl.server.session_ticket.enable").value_or(0);
    session_ticket_number  = RecGetRecordInt("proxy.config.ssl.server.session_ticket.number").value_or(0);
  }

  int                  session_ticket_enabled; ///< session ticket enabled
  int                  session_ticket_number;  ///< amount of session tickets to issue for new TLSv1.3 connections
  ats_scoped_str       addr;                   ///< IPv[64] address to match
  ats_scoped_str       cert;                   ///< certificate
  ats_scoped_str       first_cert;             ///< the first certificate name when multiple cert files are in 'ssl_cert_name'
  ats_scoped_str       ca;                     ///< CA public certificate
  ats_scoped_str       key;                    ///< Private key
  ats_scoped_str       ocsp_response;          ///< prefetched OCSP response
  ats_scoped_str       dialog;                 ///< Private key dialog
  ats_scoped_str       servername;             ///< Destination server
  bool                 rpk_enabled = false;    ///< Offer RFC 7250 raw public keys from this entry's cert/key alongside X.509
  SSLCertContextOption opt;                    ///< SSLCertContext special handling option
};

struct ssl_ticket_key_t {
  unsigned char key_name[16];
  unsigned char hmac_secret[16];
  unsigned char aes_key[16];
};

struct ssl_ticket_key_block {
  unsigned         num_keys;
  ssl_ticket_key_t keys[];
};

/** A certificate context.

    This holds data about a certificate and how it is used by the SSL logic. Current this is mainly
    the openSSL certificate and an optional action, which in turn is limited to just tunneling.

    Instances are passed around and returned when matching connections to certificates.

    Instances of this class are stored on a list and then referenced via index in that list so that
    there is exactly one place we can find all the @c SSL_CTX instances exactly once.

*/
struct SSLCertContext {
private:
  mutable std::shared_mutex ctx_mutex;
  shared_SSL_CTX            ctx;
  /// The position in the entry's certificate list of the certificate @c ctx was built from, where @c ctx was built from that
  /// certificate alone because not every certificate of the entry had the name this SSLCertContext is stored under; empty where
  /// @c ctx was made for the whole entry. A secret rotation can leave a name in the lookup that the entry's current certificates
  /// no longer have, so this is recorded rather than worked out from the names.
  std::optional<size_t> cert_index;

public:
  SSLCertContext() : ctx_mutex(), ctx(nullptr), opt(SSLCertContextOption::OPT_NONE), userconfig(nullptr) {}
  explicit SSLCertContext(SSL_CTX *c) : ctx_mutex(), ctx(c, SSL_CTX_free), opt(SSLCertContextOption::OPT_NONE), userconfig(nullptr)
  {
  }

  SSLCertContext(shared_SSL_CTX sc, SSLCertContextType ctx_type, const shared_SSLMultiCertConfigParams &u,
                 std::optional<size_t> index = std::nullopt)
    : ctx_mutex(), ctx(std::move(sc)), cert_index(index), ctx_type(ctx_type), opt(u->opt), userconfig(u)
  {
  }

  SSLCertContext(SSLCertContext const &other);
  SSLCertContext &operator=(SSLCertContext const &other);
  ~SSLCertContext() {}

  /// Threadsafe Functions to get and set shared SSL_CTX pointer
  shared_SSL_CTX getCtx();
  void           release();

  /** Replace the context together with the certificate it was built from.

      @param[in] sc The new context.
      @param[in] index The position in the entry's certificate list of the certificate @a sc was built from, where @a sc was
          built from that certificate alone because not every certificate of the entry had the name this SSLCertContext is
          stored under, or empty if @a sc was made for the whole entry.
   */
  void setCtx(shared_SSL_CTX sc, std::optional<size_t> index);

  /** The context together with the certificate it was built from, read under one lock.

      @return The current context, and the position in the entry's certificate list of the certificate the context was built
          from, where it was built from that certificate alone because not every certificate of the entry had the name this
          SSLCertContext is stored under, or empty if it was made for the whole entry.
   */
  std::pair<shared_SSL_CTX, std::optional<size_t>> getCtxAndCertIndex() const;

  /** Replace the context only if it is still the one that was read.

      A replacement built from an earlier read is refused when a rotation has replaced the context since, so that the
      replacement cannot restore a context the rotation has superseded. The contexts are compared by identity, which works
      because every writer installs a newly built context.

      @param[in] expected The context that the replacement was built from, as returned by @c getCtxAndCertIndex.
      @param[in] sc The new context.
      @param[in] index The certificate position @a sc was built from, as in @c setCtx.
      @return @c true if the context was replaced, @c false if it had changed and was left as it is.
   */
  bool setCtxIfCurrent(const shared_SSL_CTX &expected, shared_SSL_CTX sc, std::optional<size_t> index);

  SSLCertContextType              ctx_type   = SSLCertContextType::GENERIC;
  SSLCertContextOption            opt        = SSLCertContextOption::OPT_NONE; ///< Special handling option.
  shared_SSLMultiCertConfigParams userconfig = nullptr;                        ///< User provided settings
};

namespace TLSECH
{
class Keys;
}

struct SSLCertLookup : public ConfigInfo {
  std::unique_ptr<SSLContextStorage> ssl_storage;
  std::unique_ptr<SSLContextStorage> ec_storage;

  bool is_valid = true;
  /// Some entry offers or pins RFC 7250 raw public keys, so on OpenSSL certificate selection has to
  /// run before the library negotiates certificate types.
  bool     has_raw_public_keys = false;
  unsigned user_cert_count = 0; ///< Count of certificate-bearing entries successfully loaded by the last load(). Tunnel-only and
                                ///< bootstrap entries are not counted.

  /// ECH keys installed on every default context; null when ECH is not configured.
  std::shared_ptr<TLSECH::Keys> ech_keys;
  /// The ECH key files failed to load. Committing such a lookup would drop ECH, so even a partial reload must not.
  bool ech_load_failed = false;
  /// Installing the ECH keys on a default context failed while loading; set by the loader, which runs on several threads.
  mutable std::atomic<bool> ech_install_failed{false};

  int insert(const char *name, SSLCertContext const &cc);
  int insert(const IpEndpoint &address, SSLCertContext const &cc);

  /** Find certificate context by IP address.
      The IP addresses are taken from the socket @a s.
      Exact matches have priority, then wildcards. The destination address is preferred to the source address.
      @return @c A pointer to the matched context, @c nullptr if no match is found.
  */
  SSLCertContext *find(const IpEndpoint &address) const;
  SSLCertContext *find(const IpEndpoint &address, [[maybe_unused]] SSLCertContextType ctxType) const;

  /** Find the certificate context for a client connecting to @a address.
      Where each key type has its own context, a client classified as EC is looked up as by find(): an EC
      context for the address and port, else for the address alone, then the same for RSA. A client
      classified as RSA, which may be able to use an RSA certificate and isn't recognized as able to use
      EC, gets the most specific entry for the address (address and port before address alone), and that
      entry's RSA context if it has one, else its EC one.
      @param address The address the client connected to.
      @param ctxType The key type the client was classified as; GENERIC where contexts are not split by key type.
      @return @c A pointer to the matched context, @c nullptr if no match is found.
  */
  SSLCertContext *find_for_client(const IpEndpoint &address, SSLCertContextType ctxType) const;

  /** Find certificate context by name (FQDN).
      Exact matches have priority, then wildcards. Only destination based matches are checked.
      @return @c A pointer to the matched context, @c nullptr if no match is found.
  */
  SSLCertContext *find(const std::string &name, SSLCertContextType ctxType = SSLCertContextType::GENERIC) const;

  // Return the last-resort default TLS context if there is no name or address match.
  shared_SSL_CTX
  defaultContext() const
  {
    ts::bravo::shared_lock<ts::bravo::shared_mutex> lock(default_ctx_mutex);
    return ssl_default;
  }

  /** Install the ECH keys on @a ctx. A context has to hold them before it becomes the default context, because the TLS
      library decrypts ECH with the keys of the context a connection starts from.
      @return false if the lookup has ECH keys and the TLS library did not take them.
  */
  bool install_ech_keys(SSL_CTX *ctx) const;

  /// Make @a ctx the context new connections start from. It has to hold the ECH keys already, see install_ech_keys().
  void setDefaultContext(shared_SSL_CTX ctx) const;

  unsigned        count(SSLCertContextType ctxType = SSLCertContextType::GENERIC) const;
  SSLCertContext *get(unsigned i, SSLCertContextType ctxType = SSLCertContextType::GENERIC) const;

  void register_cert_secrets(std::vector<std::string> const &cert_secrets, const shared_SSLMultiCertConfigParams &policy);
  void getPolicies(const std::string &secret_name, std::set<shared_SSLMultiCertConfigParams> &policies) const;

  SSLCertLookup();
  ~SSLCertLookup() override;

private:
  mutable ts::bravo::shared_mutex default_ctx_mutex;
  mutable shared_SSL_CTX          ssl_default;

  // Keep the owning policies so secret updates do not use hostname or certificate-type fallback.
  std::unordered_map<std::string, std::set<shared_SSLMultiCertConfigParams>> cert_secret_registry;
};

void                  ticket_block_free(void *ptr);
ssl_ticket_key_block *ticket_block_alloc(unsigned count);
ssl_ticket_key_block *ticket_block_create(char *ticket_key_data, int ticket_key_len);
ssl_ticket_key_block *ssl_create_ticket_keyblock(const char *ticket_key_path);
