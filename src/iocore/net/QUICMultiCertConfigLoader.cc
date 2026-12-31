/** @file
 *
 *  A brief file description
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

#include "P_SSLCertLookup.h"
#include "P_QUICNetVConnection.h"
#include "P_SSLConfig.h"
#include "P_SSLUtils.h"
#include "iocore/net/QUICMultiCertConfigLoader.h"
#include "iocore/net/TLSSNISupport.h"
#include "iocore/net/quic/QUICConfig.h"
#include "mgmt/config/ConfigContextDiags.h"

#include <string>
#include <string_view>

int QUICCertConfig::_config_id = 0;

//
// QUICCertConfig
//
void
QUICCertConfig::startup()
{
  reconfigure();
}

void
QUICCertConfig::reconfigure(ConfigContext ctx)
{
  bool                     retStatus = true;
  SSLConfig::scoped_config params;
  SSLCertLookup           *lookup = new SSLCertLookup();

  lookup->client_ca_scope = {params->clientCADigest, params->clientCADigestFailed};

  CfgLoadInProgress(ctx, "(quic) %s loading ...", params->configFilePath);

  QUICMultiCertConfigLoader loader(params);
  auto                      errata = loader.load(lookup, _config_id == 0);
  if (!lookup->is_valid || (errata.has_severity() && errata.severity() >= ERRATA_ERROR)) {
    retStatus = false;
  }

  if (retStatus || _config_id == 0) {
    _config_id = configProcessor.set(_config_id, lookup);
  } else {
    delete lookup;
  }

  if (!errata.empty()) {
    ctx.log(errata);
  }

  if (retStatus) {
    CfgLoadComplete(ctx, "(quic) %s finished loading", params->configFilePath);
  } else {
    CfgLoadFail(ctx, "(quic) %s failed to load", params->configFilePath);
  }
}

unsigned
QUICCertConfig::config_id()
{
  return _config_id;
}

SSLCertLookup *
QUICCertConfig::acquire()
{
  return static_cast<SSLCertLookup *>(configProcessor.get(_config_id));
}

void
QUICCertConfig::release(SSLCertLookup *lookup)
{
  configProcessor.release(_config_id, lookup);
}

//
// QUICMultiCertConfigLoader
//
SSL_CTX *
QUICMultiCertConfigLoader::default_server_ssl_ctx()
{
  return quic_new_server_ssl_ctx();
}

#if TS_HAS_OPENSSL_QUIC
namespace
{
DbgCtl dbg_ctl_quic{"quic"};
} // end anonymous namespace

namespace
{
void
free_quic_sni_ex_data(void *, void *ptr, CRYPTO_EX_DATA *, int, long, void *)
{
  delete static_cast<std::string *>(ptr);
}

int
quic_sni_ex_data_index()
{
  static int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, free_quic_sni_ex_data);

  return index;
}

void
remember_quic_sni(SSL *ssl, std::string_view servername)
{
  if (ssl == nullptr || servername.empty()) {
    return;
  }

  // First, since the SNI actions depend on it.
  if (auto *snis = TLSSNISupport::getInstance(ssl); snis != nullptr) {
    snis->set_sni_server_name(servername);
  }

  auto const index = quic_sni_ex_data_index();
  if (index < 0) {
    return;
  }

  auto *stored = static_cast<std::string *>(SSL_get_ex_data(ssl, index));
  if (stored == nullptr) {
    stored = new std::string;
    if (SSL_set_ex_data(ssl, index, stored) != 1) {
      delete stored;
      return;
    }
  }
  stored->assign(servername);
}

bool
apply_quic_sni_certificate(SSL *ssl, SSL_CTX *ctx)
{
  X509     *cert = SSL_CTX_get0_certificate(ctx);
  EVP_PKEY *key  = SSL_CTX_get0_privatekey(ctx);

  if (cert == nullptr && key == nullptr) {
    return true;
  }
  if (cert == nullptr || key == nullptr) {
    return false;
  }

  if (SSL_use_certificate(ssl, cert) != 1 || SSL_use_PrivateKey(ssl, key) != 1) {
    return false;
  }

  STACK_OF(X509) *chain = nullptr;
  if (SSL_CTX_get0_chain_certs(ctx, &chain) == 1 && chain != nullptr && SSL_set1_chain(ssl, chain) != 1) {
    return false;
  }

  return true;
}

bool
select_quic_sni_context(SSL *ssl, std::string_view servername)
{
  if (servername.empty()) {
    return true;
  }

  QUICCertConfig::scoped_config lookup;
  if (!lookup) {
    Dbg(dbg_ctl_quic, "OpenSSL QUIC SNI context selection could not acquire cert lookup");
    return false;
  }

  SSLCertContext *cert_context = lookup->find(std::string(servername));
  if (cert_context == nullptr) {
    return true;
  }

  shared_SSL_CTX const selected_ctx = cert_context->getCtx();
  if (selected_ctx == nullptr) {
    Dbg(dbg_ctl_quic, "OpenSSL QUIC SNI context selection found null context for SNI '%.*s'", static_cast<int>(servername.size()),
        servername.data());
    return false;
  }

  SSL_set_SSL_CTX(ssl, selected_ctx.get());
  if (!apply_quic_sni_certificate(ssl, selected_ctx.get())) {
    Dbg(dbg_ctl_quic, "OpenSSL QUIC SNI context selection failed to apply SSL_CTX %p certificate to ssl=%p", selected_ctx.get(),
        ssl);
    return false;
  }

  return true;
}

/** Verify the client of @a ssl against the global client CA of the current configuration.

    The connection inherits the SSL_CTX the listener was created with, which a configuration reload does not
    replace, and SSL_set_SSL_CTX() does nothing on a QUIC connection. The CA's scope is taken from the same
    configuration: when a reload fails to replace it, SSLConfig already has the scope of the new CA.

    @return false if the CA could not be set, in which case the caller must fail the handshake.
 */
bool
use_current_client_ca(SSL *ssl)
{
  QUICCertConfig::scoped_config lookup;
  shared_SSL_CTX const          ctx = lookup ? lookup->defaultContext() : nullptr;

  if (ctx == nullptr || SSL_set1_verify_cert_store(ssl, SSL_CTX_get_cert_store(ctx.get())) != 1) {
    Dbg(dbg_ctl_quic, "failed to set the current client CA on ssl=%p", ssl);
    return false;
  }

  if (auto *tbs = TLSBasicSupport::getInstance(ssl); tbs != nullptr) {
    tbs->pin_client_ca_scope(lookup->client_ca_scope);
  }

  // The names sent to the client when a certificate is requested. Where the configuration has none, this
  // is an empty list rather than nullptr, which would select the listener's.
  STACK_OF(X509_NAME) *names = SSL_dup_CA_list(SSL_CTX_get_client_CA_list(ctx.get()));
  if (names == nullptr) {
    return false;
  }
  SSL_set_client_CA_list(ssl, names);

  return true;
}

std::string_view
servername_from_client_hello(SSL *ssl)
{
  unsigned char const *p         = nullptr;
  size_t               remaining = 0;
  if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_server_name, &p, &remaining) != 1 || remaining <= 2) {
    return {};
  }

  size_t len  = (static_cast<size_t>(*p++) << 8);
  len        += *p++;
  if (len + 2 != remaining) {
    return {};
  }
  remaining = len;

  if (remaining <= 3 || *p++ != TLSEXT_NAMETYPE_host_name) {
    return {};
  }
  --remaining;

  len  = (static_cast<size_t>(*p++) << 8);
  len += *p++;
  if (len + 2 > remaining) {
    return {};
  }

  return {reinterpret_cast<char const *>(p), len};
}

int
quic_client_hello_callback(SSL *ssl, int *al, void *)
{
  // OpenSSL can process the ClientHello before SSL_accept_connection() hands the connection to ATS.
  // Retry once the QUIC NetVC exists so that it can run the ClientHello hooks.
  auto *vc = dynamic_cast<QUICNetVConnection *>(TLSEventSupport::getInstance(ssl));
  if (vc == nullptr) {
    return SSL_CLIENT_HELLO_RETRY;
  }

  auto const servername = servername_from_client_hello(ssl);

  // Once the hooks have finished, OpenSSL calls back only for the ClientHello after a
  // HelloRetryRequest. The SNI actions ran for the first ClientHello, so the second must name the same
  // server (RFC 8446 section 4.1.2).
  if (vc->finished_client_hello_hooks() && servername != std::string_view{vc->get_sni_server_name()}) {
    Dbg(dbg_ctl_quic, "rejecting a ClientHello after a HelloRetryRequest that changes the server name");
    *al = SSL_AD_ILLEGAL_PARAMETER;
    return SSL_CLIENT_HELLO_ERROR;
  }
  remember_quic_sni(ssl, servername);

  // OpenSSL also calls back while a ClientHello hook is paused and once it resumes, by which time the
  // actions have run.
  if (!vc->calledHooks(TS_EVENT_SSL_CLIENT_HELLO) && (!use_current_client_ca(ssl) || !apply_sni_actions(ssl))) {
    return SSL_CLIENT_HELLO_ERROR;
  }
  if (int const result = vc->run_client_hello_hooks(ssl); result != SSL_CLIENT_HELLO_SUCCESS) {
    return result;
  }
  if (!select_quic_sni_context(ssl, servername)) {
    return SSL_CLIENT_HELLO_ERROR;
  }

  // The last point before OpenSSL looks up the session it was asked to resume.
  return bind_session_id_context_to_verify_scope(ssl) ? SSL_CLIENT_HELLO_SUCCESS : SSL_CLIENT_HELLO_ERROR;
}

int
quic_servername_callback(SSL *ssl, int *, void *)
{
  char const *servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  auto const  sni        = servername == nullptr ? std::string_view{} : std::string_view{servername};
  remember_quic_sni(ssl, sni);

  return select_quic_sni_context(ssl, sni) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_ALERT_FATAL;
}
} // end anonymous namespace

std::string_view
quic_sni_server_name(SSL *ssl)
{
  if (ssl == nullptr) {
    return {};
  }

  auto const index = quic_sni_ex_data_index();
  if (index < 0) {
    return {};
  }

  auto *stored = static_cast<std::string *>(SSL_get_ex_data(ssl, index));

  return stored == nullptr ? std::string_view{} : std::string_view{*stored};
}

void
QUICMultiCertConfigLoader::_set_handshake_callbacks(SSL_CTX *ctx)
{
  Dbg(dbg_ctl_quic, "installing OpenSSL QUIC cert callback on SSL_CTX %p", ctx);
  SSL_CTX_set_client_hello_cb(ctx, quic_client_hello_callback, nullptr);
  SSL_CTX_set_tlsext_servername_callback(ctx, quic_servername_callback);
  // These replace ssl_client_hello_callback() and ssl_cert_callback() rather than wrapping them, so
  // the server certificate types negotiated for raw public keys stay those of the default entry the
  // connection started on; see the ssl_multicert.yaml docs.
  SSL_CTX_set_cert_cb(
    ctx,
    [](SSL *ssl, void *) -> int {
      char const *servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
      auto const  sni        = servername == nullptr ? std::string_view{} : std::string_view{servername};
      remember_quic_sni(ssl, sni);

      if (!select_quic_sni_context(ssl, sni)) {
        return 0;
      }
    // Unlike applySNISettingsAfterCertHooks(), this leaves the client CA alone. Selecting the context did not
    // discard the one the SNI actions loaded, and loading its file again could install a different CA than
    // the one the session is bound to.
#if TS_HAS_TLS_SESSION_TICKET
      if (!ssl_apply_sni_session_ticket_properties(ssl)) {
        return 0;
      }
#endif

      // As with TLS over TCP, a connection whose sni.yaml client CA could not be loaded is refused even
      // where a client certificate is not requested.
      auto const *tbs = TLSBasicSupport::getInstance(ssl);

      return tbs == nullptr || tbs->verify_scope_digest_failed() ? 0 : 1;
    },
    nullptr);
}

namespace
{
int
quic_alpn_select_callback(SSL * /* ssl ATS_UNUSED */, const unsigned char **out, unsigned char *outlen, const unsigned char *in,
                          unsigned int inlen, void * /* arg ATS_UNUSED */)
{
  static constexpr unsigned char server_protos[] = {2, 'h', '3', 5, 'h', '3', '-', '2', '9', 5, 'h', '3', '-', '2', '7'};

  if (SSL_select_next_proto(const_cast<unsigned char **>(out), outlen, server_protos, sizeof(server_protos), in, inlen) ==
      OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_OK;
  }

  *out    = nullptr;
  *outlen = 0;
  return SSL_TLSEXT_ERR_ALERT_FATAL;
}
} // end anonymous namespace

bool
QUICMultiCertConfigLoader::_set_alpn_callback(SSL_CTX *ctx)
{
  SSL_CTX_set_alpn_select_cb(ctx, quic_alpn_select_callback, nullptr);
  return true;
}

bool
QUICMultiCertConfigLoader::_set_curves(SSL_CTX *ctx)
{
  QUICConfig::scoped_config params;
  if (params->server_supported_groups() == nullptr) {
    return true;
  }

  if (!SSL_CTX_set1_groups_list(ctx, params->server_supported_groups())) {
    Error("invalid QUIC groups list for server in records.config");
    return false;
  }

  return true;
}
#endif

bool
QUICMultiCertConfigLoader::_setup_session_cache(SSL_CTX * /* ctx ATS_UNUSED */)
{
  // Disabled for now
  // TODO Check if the logic in SSLMultiCertConfigLoader is reusable
  return true;
}

bool
QUICMultiCertConfigLoader::_set_cipher_suites_for_legacy_versions(SSL_CTX * /* ctx ATS_UNUSED */)
{
  // Do not set this since QUIC only uses TLS 1.3
  return true;
}

bool
QUICMultiCertConfigLoader::_set_info_callback(SSL_CTX *ctx)
{
  SSL_CTX_set_info_callback(ctx, SSLHandshakeInfoCallback);
  return true;
}

bool
QUICMultiCertConfigLoader::_set_npn_callback(SSL_CTX * /* ctx ATS_UNUSED */)
{
  // Do not set a callback for NPN since QUIC doesn't use it
  return true;
}

const char *
QUICMultiCertConfigLoader::_debug_tag() const
{
  return "quic";
}

bool
QUICMultiCertConfigLoader::_should_track_load_metrics() const
{
  return false;
}
