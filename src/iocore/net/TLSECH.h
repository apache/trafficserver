/** @file

  Encrypted Client Hello (RFC 9849) for the client-facing server.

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

#include <openssl/ssl.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "swoc/Errata.h"
#include "tscore/ink_config.h"
#include "tsutil/ts_errata.h"

#include "iocore/net/TLSSNISupport.h"

namespace TLSECH
{
/// The encrypted_client_hello extension code point, which is also the ECHConfig version (RFC 9849 sections 4 and 11.1).
constexpr uint16_t EXTENSION_TYPE = 0xfe0d;

/// The fields of one ECHConfig that the load-time checks need.
struct ParsedConfig {
  uint8_t          config_id = 0;
  uint16_t         kem_id    = 0;
  std::string_view public_key;
  std::string_view public_name;
  /// The whole ECHConfig, version and length included, in the form the TLS library takes it.
  std::string_view encoded;
};

/** Split the ECHConfigList @a list, length prefix included as published in DNS, into its ECHConfigs.

    The views in @a out point into @a list.
    @return false with @a error set if @a list is malformed or holds an ECHConfig of another version.
 */
bool parse_config_list(std::string_view list, std::vector<ParsedConfig> &out, std::string &error);

/** The ECH keys from proxy.config.ssl.server.ech.filename.

    The TLS libraries decrypt ECH before any ATS callback runs, with the keys of the context the
    connection was created from, so these go on every default context and nowhere else.
 */
class Keys
{
public:
  /** Load the RFC 9934 files at @a paths. Only the first file's key is current and is advertised in
      retry configs; the later files hold previous keys, kept so that clients with cached DNS records
      can still connect.

      @return nullptr, with an Error noted in @a errata, if any file cannot be read, has no X25519
      private key, has an ECHConfig the key does not match, or uses a config_id another key uses.
   */
  static std::shared_ptr<Keys> load(std::vector<std::string> const &paths, swoc::Errata &errata);

  /// Install the keys on @a ctx, a default context that connections are created from.
  bool install(SSL_CTX *ctx) const;

  /// The public names of all loaded ECHConfigs, which a client whose ECH is rejected authenticates.
  std::vector<std::string> const &
  public_names() const
  {
    return _public_names;
  }

  /// Identifies which ECHConfigs these keys decrypt and advertise; equal for equal key sets, and
  /// never empty, so that an empty string can stand for no keys.
  std::string const &
  fingerprint() const
  {
    return _fingerprint;
  }

  Keys() = default;
  ~Keys();
  Keys(Keys const &)            = delete;
  Keys &operator=(Keys const &) = delete;

private:
  std::vector<std::string> _public_names;
  std::string              _fingerprint;
#if HAVE_SSL_CTX_SET1_ECH_KEYS
  SSL_ECH_KEYS *_keys = nullptr;
#elif HAVE_SSL_CTX_SET1_ECHSTORE
  OSSL_ECHSTORE *_store = nullptr;
#endif
};

/** Whether the handshake on @a ssl decrypted ECH.

    On OpenSSL this allocates, so it is called only where the ClientHello carries an inner ECH
    extension, or on paths as rare as a blind tunnel.
 */
bool accepted(SSL *ssl);

/** Count ECH in the ClientHello @a ch, and refuse an inner ECH extension received directly when ECH
    keys are installed on the context @a ssl was created from (RFC 9849 section 7).

    Must run before the connection switches to a per-name context.
    @return false if the handshake must be aborted with an illegal_parameter alert.
 */
bool on_client_hello(SSL *ssl, TLSSNISupport::ClientHello &ch);

/// Whether the QUIC transport error @a error_code carries the ech_required alert. Over QUIC, a TLS
/// alert arrives as a CRYPTO_ERROR, 0x0100 plus the alert (RFC 9000 section 20.1, RFC 9001 section 4.8).
constexpr bool
is_quic_ech_required(uint64_t error_code)
{
  constexpr uint64_t QUIC_CRYPTO_ERROR_BASE = 0x0100;
  constexpr uint64_t ECH_REQUIRED_ALERT     = 121; // RFC 9849 section 11.2

  return error_code == QUIC_CRYPTO_ERROR_BASE + ECH_REQUIRED_ALERT;
}

/// Count a QUIC connection the peer closed with the transport error @a error_code.
void on_quic_peer_close(uint64_t error_code);
} // namespace TLSECH
