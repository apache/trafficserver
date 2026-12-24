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

#pragma once

#include "iocore/net/SSLMultiCertConfigLoader.h"
#include "iocore/eventsystem/ConfigProcessor.h"
#include "tscore/ink_config.h"

#include <mutex>
#include <string>
#include <string_view>

namespace TLSECH
{
class Keys;
}

class QUICCertConfig
{
public:
  static void           startup();
  static void           reconfigure(ConfigContext ctx = {});
  static SSLCertLookup *acquire();
  static void           release(SSLCertLookup *lookup);

  /// The ConfigProcessor slot acquire() reads.
  static unsigned config_id();
  using scoped_config = ConfigProcessor::scoped_config<QUICCertConfig, SSLCertLookup>;

#if TS_HAS_OPENSSL_QUIC
  /** Record the ECH keys of the configuration an OpenSSL QUIC listener started from.

      OpenSSL copies them from the listener's context into every connection it accepts, and the
      listener lives until shutdown, so a reload cannot reach them; reconfigure() warns when it
      loads different keys.
   */
  static void set_listener_ech_keys(TLSECH::Keys const *keys);
#endif

private:
  static int _config_id;
#if TS_HAS_OPENSSL_QUIC
  static std::mutex _listener_ech_mutex;
  static bool       _listener_started;
  /// TLSECH::Keys::fingerprint() of the listener's keys, empty for none. The fingerprint and not the
  /// keys, so that no OpenSSL object is freed by static destruction at exit.
  static std::string _listener_ech_fingerprint;
#endif
};

#if TS_HAS_OPENSSL_QUIC
std::string_view quic_sni_server_name(SSL *ssl);
#endif

class QUICMultiCertConfigLoader : public SSLMultiCertConfigLoader
{
public:
  QUICMultiCertConfigLoader(const SSLConfigParams *p) : SSLMultiCertConfigLoader(p) {}

  virtual SSL_CTX *default_server_ssl_ctx() override;

private:
  const char *_debug_tag() const override;
  bool        _should_track_load_metrics() const override;
#if TS_HAS_OPENSSL_QUIC
  virtual void _set_handshake_callbacks(SSL_CTX *ctx) override;
  virtual bool _set_alpn_callback(SSL_CTX *ctx) override;
  virtual bool _set_curves(SSL_CTX *ctx) override;
#endif
  virtual bool _setup_session_cache(SSL_CTX *ctx) override;
  virtual bool _set_cipher_suites_for_legacy_versions(SSL_CTX *ctx) override;
  virtual bool _set_info_callback(SSL_CTX *ctx) override;
  virtual bool _set_npn_callback(SSL_CTX *ctx) override;
};
