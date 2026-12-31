/**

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

#include "P_SSLCertLookup.h"
#include "iocore/net/SSLTypes.h"
#include "iocore/net/TLSBasicSupport.h"
#include "swoc/MemSpan.h"
#include "tscore/Diags.h"
#include "tscore/Ptr.h"
#include "tscore/ScopedOpenSSL.h"

#define OPENSSL_THREAD_DEFINES
#if __has_include(<openssl/opensslconf.h>)
#include <openssl/opensslconf.h>
#endif
#include <openssl/ssl.h>
#include <memory>
#include <optional>
#include <string_view>
#include <string>
#include <utility>

class NetVConnection;

using ssl_error_t = int;

/// Return the SSL Curve ID associated with the specified SSL connection
ssl_curve_id SSLGetCurveNID(SSL *ssl);

/// Return the TLS Group Name associated with the specified SSL connection.
std::string_view SSLGetGroupName(SSL *ssl);

/// Format TLS signature-scheme code points as dash-separated decimal values, excluding GREASE.
std::string SSLFormatSignatureAlgorithms(swoc::MemSpan<uint16_t const> algorithms);

/// Return the peer's offered TLS signature schemes in wire order.
std::string SSLGetOfferedSignatureAlgorithms(SSL *ssl);

/// Return the TLS signature scheme used locally to authenticate the current handshake.
std::string SSLGetNegotiatedSignatureAlgorithm(SSL *ssl);

/// Capture TLS signature information while the TLS library still exposes the selected scheme.
void SSLHandshakeInfoCallback(const SSL *ssl, int where, int ret);

SSL_SESSION *SSLSessionDup(SSL_SESSION *sess);

enum class SSLCertContextType;

struct SSLLoadingContext {
  SSL_CTX           *ctx;
  SSLCertContextType ctx_type;

  explicit SSLLoadingContext(SSL_CTX *c, SSLCertContextType ctx_type) : ctx(c), ctx_type(ctx_type) {}
};

// Create a new SSL server context fully configured (cert and keys are optional).
// Used by TS API (TSSslServerContextCreate and TSSslServerCertUpdate)
// When cert_path and cert_index are given, the context is built from only the line's certificate at that position before
// cert_path is loaded into it.
SSL_CTX *SSLCreateServerContext(const SSLConfigParams *params, const SSLMultiCertConfigParams *sslMultiCertSettings,
                                const char *cert_path = nullptr, const char *key_path = nullptr,
                                std::optional<size_t> cert_index = std::nullopt);

/** Returns the name of the public key algorithm of a context's current leaf certificate.

    Equal names mean the same algorithm. An EC key's curve and an RSA key's size are not part of it.

    @param[in] ctx The context.
    @return The name, or an empty string if the context has no leaf or its algorithm cannot be read.
 */
std::string SSLContextLeafKeyAlgorithm(SSL_CTX *ctx);

// Release SSL_CTX and the associated data. This works for both
// client and server contexts and gracefully accepts nullptr.
// Used by TS API (TSSslContextDestroy)
void SSLReleaseContext(SSL_CTX *ctx);

// Initialize the SSL library.
void SSLInitializeLibrary();

// Initialize SSL library based on configuration settings
void SSLPostConfigInitialize();

// Attach a NetVConnection back pointer to an SSL object.
void NetVCAttach(SSL *ssl, NetVConnection *vc);

// Detach the NetVConnection back pointer from an SSL object.
void NetVCDetach(SSL *ssl);

// Return the NetVConnection attached to this SSL object, or nullptr. It is an SSLNetVConnection or a
// QUICNetVConnection; use cast_to_derived() only where the type is known.
NetVConnection *NetVCAccess(const SSL *ssl);

/** Set whether a connection uses session tickets, for its SSL_OP_NO_TICKET option.

    Safe to call from a TLS library callback. OpenSSL's QUIC implementation holds a lock while it runs
    the callbacks, and its SSL_set_options() and SSL_clear_options() take the same lock, so calling them
    there would block the thread forever. This leaves the option of such a connection alone, and
    ssl_callback_session_ticket() ignores the tickets a client offers where they are disabled.

    @param ssl The connection to change.
    @param is_enabled Whether the connection uses session tickets.
 */
void ssl_set_session_ticket_enabled(SSL *ssl, bool is_enabled);

#if TS_HAS_TLS_SESSION_TICKET
/** Apply the session ticket settings that sni.yaml has for @a ssl's connection.

    @return false if a setting could not be applied, in which case the caller must fail the handshake.
 */
bool ssl_apply_sni_session_ticket_properties(SSL *ssl);
#endif

void setClientCertLevel(SSL *ssl, uint8_t certLevel);
void setClientCertCACerts(SSL *ssl, const char *file, const char *dir);

/** The client credentials a connection trusts beyond the global X.509 settings: those of the sni.yaml
    verify_client action that covered it, or else the raw public keys proxy.config.ssl.CA.rpk.filename
    names.

    Built once when the configuration is loaded and shared by every connection it covers. Each
    connection holds a reference, so a reload during a handshake cannot free it.
 */
struct ClientTrust : public RefCountObjInHeap {
  ClientTrust(std::shared_ptr<const SSLRPKUtils::TrustedKeySet> keys, std::string digest, bool x509)
    : rpk_keys(std::move(keys)), rpk_digest(std::move(digest)), x509(x509)
  {
  }

  /// The raw public keys a client may present, or nullptr if the connection accepts none.
  std::shared_ptr<const SSLRPKUtils::TrustedKeySet> const rpk_keys;
  /// Identifies rpk_keys in the session id context, taken once when the set was loaded.
  std::string const rpk_digest;
  /// Whether an X.509 client certificate may authenticate at all. False where a host names only raw
  /// public keys; that set then replaces proxy.config.ssl.CA.cert.filename as well.
  bool const x509;
};

/** Attach @a trust to @a ssl's connection, in place of the global settings and of any trust attached
    earlier.

    @param ssl The connection the trust applies to.
    @param trust The trust to attach; the connection takes a reference to it.
    @return false if the trust could not be attached, or raw public keys were given to a build
      without raw public key support.
 */
bool setClientTrust(SSL *ssl, ClientTrust *trust);

/** Apply the sni.yaml client CA and session ticket settings once the TS_EVENT_SSL_CERT hooks finish.

    Certificate selection and the hooks can switch the SSL_CTX, which discards the client CA store.

    @return false if the handshake must fail.
 */
bool applySNISettingsAfterCertHooks(SSL *ssl);

/** Run the sni.yaml actions for the server name of @a ssl's connection, then settle which client
    credentials it accepts.

    Call it once for a ClientHello, from the TLS library's ClientHello callback, after recording the
    server name in the connection's TLSSNISupport.

    @return false if an action refused the connection or a setting could not be applied, in which case
      the caller must fail the handshake.
 */
bool apply_sni_actions(SSL *ssl);

/** Bind the sessions @a ssl's connection creates or resumes to its client verification scope, so that
    one accepted under one sni.yaml policy does not resume under another.

    Call it from the TLS library's ClientHello callback, after apply_sni_actions() and the
    TS_EVENT_SSL_CLIENT_HELLO hooks.

    @return false if the handshake must fail.
 */
bool bind_session_id_context_to_verify_scope(SSL *ssl);

/** Digest the client CA scope named by @a file and @a dir, for the session id context.

    @return The digest, or no value when neither location is set. A set location that cannot be read
      also yields no value, with @a failed set, so the caller refuses to resume rather than falling
      back to a different scope.
 */
std::optional<TLSBasicSupport::VerifyScopeDigest> digestClientCAScope(std::string_view file, std::string_view dir, bool &failed);
void                                              setTLSValidProtocols(SSL *ssl, unsigned long proto_mask, unsigned long max_mask);

// Helper functions to retrieve sni name or ip address from a SSL object
// Used as part of the lookup key into the origin server session cache
std::string get_sni_addr(SSL *ssl);

// Helper functions to retrieve server verify policy and properties from a SSL object
// Used as part of the lookup key into the origin server session cache
std::string get_verify_str(SSL *ssl);

struct ats_wildcard_matcher {
  ats_wildcard_matcher()
  {
    if (!regex.compile(R"(^\*\.[^\*.]+)")) {
      Fatal("failed to compile TLS wildcard matching regex");
    }
  }

  ~ats_wildcard_matcher() {}
  bool
  match(const char *hostname) const
  {
    return regex.exec(hostname);
  }

private:
  Regex regex;
};

/** Reads a PEM private key without setting it on a context.

    @param ctx The context whose default password callback decrypts an encrypted key.
    @param key_path The configured key path, used only in debug messages; empty when none is configured.
    @param secret The contents of the key file, or of the certificate file when the key follows the certificate there.
    @return The key, or null if @a secret holds none that can be read.
 */
scoped_PKEY TLSReadPrivateKey(SSL_CTX *ctx, std::string_view key_path, std::string_view secret);
