/** @file

  TLSSBasicSupport.cc provides implementations for
  TLSBasicSupport methods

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

#include "P_SSLUtils.h"
#include "SSLStats.h"
#include "iocore/net/TLSBasicSupport.h"
#if defined(OPENSSL_IS_BORINGSSL)
#include "tscore/Diags.h" // For Warning
#endif                    // OPENSSL_IS_BORINGSSL
#include "tsutil/DbgCtl.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <utility>

int TLSBasicSupport::_ex_data_index = -1;

namespace
{
DbgCtl dbg_ctl_ssl{"ssl"};

// The lowest and the highest TLS version that @a ssl accepts, as offsets from TLS 1.0. If it accepts
// none, the pair is inverted, so that a limit specified for one end decides the range alone.
std::pair<int, int>
get_enabled_version_range(SSL *ssl)
{
  constexpr std::array NO_VERSION{SSL_OP_NO_TLSv1, SSL_OP_NO_TLSv1_1, SSL_OP_NO_TLSv1_2, SSL_OP_NO_TLSv1_3};
  constexpr int        LAST = NO_VERSION.size() - 1;

  // 0 means no limit
  int const  min     = SSL_get_min_proto_version(ssl);
  int const  max     = SSL_get_max_proto_version(ssl);
  auto const options = SSL_get_options(ssl);

  std::pair<int, int> range{LAST, 0};
  for (int i = 0; i <= LAST; ++i) {
    int const version = TLS1_VERSION + i;
    if ((min == 0 || version >= min) && (max == 0 || version <= max) && (options & NO_VERSION[i]) == 0) {
      range.first  = std::min(range.first, i);
      range.second = std::max(range.second, i);
    }
  }
  return range;
}

#if defined(OPENSSL_IS_BORINGSSL) || HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS || HAVE_SSL_GET_NEGOTIATED_GROUP
// Counts a handshake against the key exchange group @a ssl negotiated, or against OTHER when that
// group has no counter of its own. A handshake without a group, such as a TLS 1.2 RSA key exchange,
// is not counted.
void
increment_group_metric(TLSGroupMetricMap &group_map, SSL *ssl)
{
#if defined(OPENSSL_IS_BORINGSSL)
  uint16_t const group_id = SSL_get_group_id(ssl);
  if (group_id == 0) {
    return;
  }
  char const *group_name = SSL_get_group_name(group_id);
  if (group_name == nullptr) {
    Warning("Unknown TLS Group");
    return;
  }
  TLSGroupMetricMap::key_type const key{group_name};
  TLSGroupMetricMap::key_type const other_key{"OTHER"};
#elif HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS
  std::string_view const group_name = SSLGetGroupName(ssl);
  if (group_name.empty()) {
    return;
  }
  TLSGroupMetricMap::key_type const key{group_name};
  TLSGroupMetricMap::key_type const other_key{"OTHER"};
#else
  int const nid = SSL_get_negotiated_group(ssl);
  if (nid == NID_undef) {
    return;
  }
  TLSGroupMetricMap::key_type const key{nid};
  TLSGroupMetricMap::key_type const other_key{SSL_GROUP_STAT_OTHER_KEY};
#endif

  auto it = group_map.find(key);
  if (it == group_map.end()) {
    it = group_map.find(other_key);
  }
  if (it == group_map.end()) {
#if defined(OPENSSL_IS_BORINGSSL)
    Warning("Unknown TLS Group");
#endif
    return;
  }
  Metrics::Counter::increment(it->second);
}
#endif // OPENSSL_IS_BORINGSSL or HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS or HAVE_SSL_GET_NEGOTIATED_GROUP

// Counts an outbound handshake against the TLS version it negotiated.
void
increment_origin_version_metric(int version)
{
  switch (version) {
  case SSL3_VERSION:
    Metrics::Counter::increment(ssl_rsb.origin_server_total_sslv3);
    break;
  case TLS1_VERSION:
    Metrics::Counter::increment(ssl_rsb.origin_server_total_tlsv1);
    break;
  case TLS1_1_VERSION:
    Metrics::Counter::increment(ssl_rsb.origin_server_total_tlsv11);
    break;
  case TLS1_2_VERSION:
    Metrics::Counter::increment(ssl_rsb.origin_server_total_tlsv12);
    break;
#ifdef TLS1_3_VERSION
  case TLS1_3_VERSION:
    Metrics::Counter::increment(ssl_rsb.origin_server_total_tlsv13);
    break;
#endif
  default:
    Dbg(dbg_ctl_ssl, "Unrecognized origin SSL version %d", version);
    break;
  }
}

// Counts an outbound handshake against the cipher it negotiated, or against OTHER when that cipher
// has no counter of its own.
void
increment_origin_cipher_metric(SSL const *ssl)
{
  SSL_CIPHER const *cipher = SSL_get_current_cipher(ssl);
  if (cipher == nullptr) {
    return;
  }

  auto it = origin_cipher_map.find(SSL_CIPHER_get_name(cipher));
  if (it == origin_cipher_map.end()) {
    it = origin_cipher_map.find(SSL_CIPHER_STAT_OTHER);
  }
  // The counters are registered from the inbound TLS configuration; without one there are none.
  if (it != origin_cipher_map.end()) {
    Metrics::Counter::increment(it->second);
  }
}

} // end anonymous namespace

void
TLSBasicSupport::initialize()
{
  ink_assert(_ex_data_index == -1);
  if (_ex_data_index == -1) {
    _ex_data_index = SSL_get_ex_new_index(0, (void *)"TLSBasicSupport index", nullptr, nullptr, nullptr);
  }
}

TLSBasicSupport *
TLSBasicSupport::getInstance(SSL *ssl)
{
  return static_cast<TLSBasicSupport *>(SSL_get_ex_data(ssl, _ex_data_index));
}

void
TLSBasicSupport::bind(SSL *ssl, TLSBasicSupport *srs)
{
  SSL_set_ex_data(ssl, _ex_data_index, srs);
}

void
TLSBasicSupport::unbind(SSL *ssl)
{
  SSL_set_ex_data(ssl, _ex_data_index, nullptr);
}

void
TLSBasicSupport::clear()
{
  this->_verify_scope_digest.reset();
  this->_verify_scope_digest_failed   = false;
  this->_tls_handshake_begin_time     = 0;
  this->_tls_handshake_end_time       = 0;
  this->_tls_handshake_bytes_measured = false;
  this->_tls_handshake_bytes_in       = 0;
  this->_tls_handshake_bytes_out      = 0;
  this->_tls_offered_signature_algorithms.reset();
  this->_tls_negotiated_signature_algorithm.reset();
}

// Returns true only on the first call that reads from the BIOs, so callers
// can distinguish fresh values (for metrics) from cached ones.
bool
TLSBasicSupport::get_tls_handshake_bytes(uint64_t &bytes_in, uint64_t &bytes_out) const
{
  if (_tls_handshake_bytes_measured) {
    bytes_in  = _tls_handshake_bytes_in;
    bytes_out = _tls_handshake_bytes_out;
    return false;
  }

  SSL *ssl = this->_get_ssl_object();
  if (ssl == nullptr) {
    bytes_in  = 0;
    bytes_out = 0;
    return false;
  }

  BIO *rbio = SSL_get_rbio(ssl);
  BIO *wbio = SSL_get_wbio(ssl);

  uint64_t bio_in  = rbio ? BIO_number_read(rbio) : 0;
  uint64_t bio_out = wbio ? BIO_number_written(wbio) : 0;

  bytes_in = _tls_handshake_bytes_in = bio_in;
  bytes_out = _tls_handshake_bytes_out = bio_out;
  _tls_handshake_bytes_measured        = true;

  return true;
}

TLSHandle
TLSBasicSupport::get_tls_handle() const
{
  return this->_get_ssl_object();
}

const char *
TLSBasicSupport::get_tls_protocol_name() const
{
  auto ssl = this->_get_ssl_object();
  if (ssl) {
    return SSL_get_version(ssl);
  } else {
    return nullptr;
  }
}

const char *
TLSBasicSupport::get_tls_cipher_suite() const
{
  auto ssl = this->_get_ssl_object();
  if (ssl) {
    return SSL_get_cipher_name(ssl);
  } else {
    return nullptr;
  }
}

const char *
TLSBasicSupport::get_tls_curve() const
{
  auto ssl = this->_get_ssl_object();

  if (!ssl) {
    return nullptr;
  }
  ssl_curve_id curve = this->_get_tls_curve();
#if !HAVE_SSL_GET_CURVE_NAME
  if (curve == NID_undef) {
    return nullptr;
  }
  return OBJ_nid2sn(curve);
#else
  if (curve == 0) {
    return nullptr;
  }
  return SSL_get_curve_name(curve);
#endif
}

std::string_view
TLSBasicSupport::get_tls_group() const
{
  auto ssl = this->_get_ssl_object();

  if (!ssl) {
    return "";
  }

  return this->_get_tls_group();
}

std::string_view
TLSBasicSupport::get_tls_offered_signature_algorithms() const
{
  if (!this->_tls_offered_signature_algorithms.has_value()) {
    this->_tls_offered_signature_algorithms =
      this->_get_ssl_object() == nullptr ? "" : this->_get_tls_offered_signature_algorithms();
  }

  return *this->_tls_offered_signature_algorithms;
}

std::string_view
TLSBasicSupport::get_tls_negotiated_signature_algorithm() const
{
  if (!this->_tls_negotiated_signature_algorithm.has_value()) {
    this->_tls_negotiated_signature_algorithm =
      this->_get_ssl_object() == nullptr ? "" : this->_get_tls_negotiated_signature_algorithm();
  }

  return *this->_tls_negotiated_signature_algorithm;
}

void
TLSBasicSupport::capture_tls_offered_signature_algorithms()
{
  std::string offered = this->_get_ssl_object() == nullptr ? "" : this->_get_tls_offered_signature_algorithms();

  if (!offered.empty() || !this->_tls_offered_signature_algorithms.has_value()) {
    this->_tls_offered_signature_algorithms = std::move(offered);
  }
}

void
TLSBasicSupport::capture_tls_offered_signature_algorithms(std::string offered)
{
  this->_tls_offered_signature_algorithms = std::move(offered);
}

void
TLSBasicSupport::capture_tls_negotiated_signature_algorithm()
{
  this->_tls_negotiated_signature_algorithm =
    this->_get_ssl_object() == nullptr ? "" : this->_get_tls_negotiated_signature_algorithm();
}

ink_hrtime
TLSBasicSupport::get_tls_handshake_begin_time() const
{
  return this->_tls_handshake_begin_time;
}

ink_hrtime
TLSBasicSupport::get_tls_handshake_end_time() const
{
  return this->_tls_handshake_end_time;
}

bool
TLSBasicSupport::is_tls_handshake_complete() const
{
  return this->_is_tls_handshake_complete();
}

void
TLSBasicSupport::set_valid_tls_protocols(unsigned long proto_mask, unsigned long max_mask)
{
  auto ssl = this->_get_ssl_object();
  SSL_set_options(ssl, proto_mask);
  SSL_clear_options(ssl, max_mask & ~proto_mask);
}

void
TLSBasicSupport::set_valid_tls_version_range(int min, int max)
{
  auto ssl = this->_get_ssl_object();

  if (min < 0 || max < 0) {
    auto const [current_min, current_max] = get_enabled_version_range(ssl);
    // An unspecified limit gives way only if the range would be empty otherwise.
    if (min < 0) {
      min = std::min(current_min, max);
    } else {
      max = std::max(current_max, min);
    }
  }

  // Ignore available versions set by SSL_(CTX_)set_options if a range is specified
  SSL_clear_options(ssl, SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 | SSL_OP_NO_TLSv1_2 | SSL_OP_NO_TLSv1_3);
  SSL_set_min_proto_version(ssl, TLS1_VERSION + min);
  SSL_set_max_proto_version(ssl, TLS1_VERSION + max);
}

void
TLSBasicSupport::set_legacy_cipher_suite(std::string const &cipher_suite)
{
  auto ssl = this->_get_ssl_object();
  SSL_set_cipher_list(ssl, cipher_suite.c_str());
}

void
TLSBasicSupport::set_cipher_suite([[maybe_unused]] std::string const &cipher_suite)
{
#if TS_USE_TLS_SET_CIPHERSUITES
  auto ssl = this->_get_ssl_object();
  SSL_set_ciphersuites(ssl, cipher_suite.c_str());
#endif
}

bool
TLSBasicSupport::set_groups_list(std::string const &groups_list)
{
  auto ssl = this->_get_ssl_object();
  return SSL_set1_groups_list(ssl, groups_list.c_str());
}

int
TLSBasicSupport::verify_certificate(X509_STORE_CTX *ctx)
{
  // See comments in SSLNetVConnection::_verify_certificate
  this->_cert_to_verify = ctx;
  int ret               = this->_verify_certificate(ctx);
  this->_cert_to_verify = nullptr;

  return ret;
}

X509_STORE_CTX *
TLSBasicSupport::get_tls_cert_to_verify() const
{
  return this->_cert_to_verify;
}

void
TLSBasicSupport::set_verify_scope_digest(std::optional<VerifyScopeDigest> const &digest)
{
  this->_verify_scope_digest        = digest;
  this->_verify_scope_digest_failed = false;
}

void
TLSBasicSupport::mark_verify_scope_digest_failed()
{
  this->_verify_scope_digest.reset();
  this->_verify_scope_digest_failed = true;
}

bool
TLSBasicSupport::verify_scope_digest_failed() const
{
  return this->_verify_scope_digest_failed;
}

std::optional<TLSBasicSupport::VerifyScopeDigest> const &
TLSBasicSupport::get_verify_scope_digest() const
{
  return this->_verify_scope_digest;
}

void
TLSBasicSupport::_record_tls_handshake_begin_time()
{
  this->_tls_handshake_begin_time = ink_get_hrtime();
}

void
TLSBasicSupport::_record_tls_handshake_end_time()
{
  this->_tls_handshake_end_time       = ink_get_hrtime();
  const ink_hrtime ssl_handshake_time = this->_tls_handshake_end_time - this->_tls_handshake_begin_time;

  Dbg(dbg_ctl_ssl, "ssl handshake time:%" PRId64, ssl_handshake_time);
  Metrics::Counter::increment(ssl_rsb.total_handshake_time, ssl_handshake_time);

  // Record per-group handshake time
#if defined(OPENSSL_IS_BORINGSSL)
  SSL     *ssl      = this->_get_ssl_object();
  uint16_t group_id = SSL_get_group_id(ssl);
  if (group_id != 0) {
    const char *group_name = SSL_get_group_name(group_id);
    if (auto it = tls_group_handshake_time_map.find(group_name); it != tls_group_handshake_time_map.end()) {
      Metrics::Counter::increment(it->second, ssl_handshake_time);
    }
  }
#elif HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS
  SSL             *ssl        = this->_get_ssl_object();
  std::string_view group_name = SSLGetGroupName(ssl);
  if (!group_name.empty()) {
    std::string group_str(group_name);
    if (auto it = tls_group_handshake_time_map.find(group_str); it != tls_group_handshake_time_map.end()) {
      Metrics::Counter::increment(it->second, ssl_handshake_time);
    } else {
      auto other = tls_group_handshake_time_map.find("OTHER");
      if (other != tls_group_handshake_time_map.end()) {
        Metrics::Counter::increment(other->second, ssl_handshake_time);
      }
    }
  }
#elif HAVE_SSL_GET_NEGOTIATED_GROUP
  SSL *ssl = this->_get_ssl_object();
  int  nid = SSL_get_negotiated_group(const_cast<SSL *>(ssl));
  if (nid != NID_undef) {
    if (auto it = tls_group_handshake_time_map.find(nid); it != tls_group_handshake_time_map.end()) {
      Metrics::Counter::increment(it->second, ssl_handshake_time);
    } else {
      auto other = tls_group_handshake_time_map.find(SSL_GROUP_STAT_OTHER_KEY);
      if (other != tls_group_handshake_time_map.end()) {
        Metrics::Counter::increment(other->second, ssl_handshake_time);
      }
    }
  }
#endif
}

void
TLSBasicSupport::_update_end_of_handshake_stats()
{
  Metrics::Counter::increment(ssl_rsb.total_success_handshake_count_in);

  // Only a full handshake runs the asymmetric signature (a resumed one skips it); count those
  // signatures by the server private-key type.
  {
    const SSL *ssl = this->_get_ssl_object();
    if (ssl != nullptr && !SSL_session_reused(ssl)) {
      if (EVP_PKEY *pkey = SSL_get_privatekey(ssl); pkey != nullptr) {
        switch (EVP_PKEY_id(pkey)) {
        case EVP_PKEY_RSA:
        case EVP_PKEY_RSA_PSS:
          Metrics::Counter::increment(ssl_rsb.handshake_sign_rsa);
          break;
        case EVP_PKEY_EC:
          Metrics::Counter::increment(ssl_rsb.handshake_sign_ecdsa);
          break;
        default:
          Metrics::Counter::increment(ssl_rsb.handshake_sign_other);
          break;
        }
      }
    }
  }

#if defined(OPENSSL_IS_BORINGSSL) || HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS || HAVE_SSL_GET_NEGOTIATED_GROUP
  increment_group_metric(tls_group_map, this->_get_ssl_object());
#endif
}

void
TLSBasicSupport::_update_end_of_outbound_handshake_stats()
{
  SSL *ssl = this->_get_ssl_object();
  if (ssl == nullptr) {
    return;
  }

  increment_origin_version_metric(SSL_version(ssl));
  increment_origin_cipher_metric(ssl);
#if defined(OPENSSL_IS_BORINGSSL) || HAVE_SSL_CTX_GET0_IMPLEMENTED_GROUPS || HAVE_SSL_GET_NEGOTIATED_GROUP
  increment_group_metric(origin_tls_group_map, ssl);
#endif
}
