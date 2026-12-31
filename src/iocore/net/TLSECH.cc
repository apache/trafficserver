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

#include "TLSECH.h"

#include "P_SSLUtils.h"
#include "SSLStats.h"

#include "swoc/bwf_base.h"
#include "swoc/swoc_file.h"
#include "tsutil/DbgCtl.h"
#include "tsutil/PostScript.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <atomic>
#include <system_error>
#include <utility>

#if HAVE_SSL_CTX_SET1_ECH_KEYS
#include <openssl/hpke.h>
#endif

namespace
{
/// Reads the TLS presentation language encodings of RFC 8446 section 3 from a byte string.
class Reader
{
public:
  explicit Reader(std::string_view data) : _data(data) {}

  bool
  u8(uint8_t &out)
  {
    if (_data.size() < 1) {
      return false;
    }
    out = static_cast<uint8_t>(_data[0]);
    _data.remove_prefix(1);
    return true;
  }

  bool
  u16(uint16_t &out)
  {
    if (_data.size() < 2) {
      return false;
    }
    out = static_cast<uint16_t>(static_cast<uint8_t>(_data[0]) << 8 | static_cast<uint8_t>(_data[1]));
    _data.remove_prefix(2);
    return true;
  }

  bool
  bytes(size_t len, std::string_view &out)
  {
    if (_data.size() < len) {
      return false;
    }
    out = _data.substr(0, len);
    _data.remove_prefix(len);
    return true;
  }

  bool
  u8_prefixed(std::string_view &out)
  {
    uint8_t len;
    return u8(len) && bytes(len, out);
  }

  bool
  u16_prefixed(std::string_view &out)
  {
    uint16_t len;
    return u16(len) && bytes(len, out);
  }

  std::string_view
  rest() const
  {
    return _data;
  }

  bool
  empty() const
  {
    return _data.empty();
  }

private:
  std::string_view _data;
};

} // namespace

namespace TLSECH
{
bool
parse_config_list(std::string_view list, std::vector<ParsedConfig> &out, std::string &error)
{
  Reader           outer{list};
  std::string_view configs;

  if (!outer.u16_prefixed(configs) || !outer.empty() || configs.empty()) {
    error = "malformed ECHConfigList";
    return false;
  }

  Reader reader{configs};
  while (!reader.empty()) {
    auto const       start = reader.rest();
    uint16_t         version;
    std::string_view contents;

    if (!reader.u16(version) || !reader.u16_prefixed(contents)) {
      error = "malformed ECHConfig";
      return false;
    }
    if (version != EXTENSION_TYPE) {
      error = "ECHConfig version is not RFC 9849's";
      return false;
    }

    ParsedConfig     config;
    Reader           fields{contents};
    std::string_view cipher_suites;
    uint8_t          maximum_name_length;
    std::string_view extensions;

    if (!fields.u8(config.config_id) || !fields.u16(config.kem_id) || !fields.u16_prefixed(config.public_key) ||
        !fields.u16_prefixed(cipher_suites) || !fields.u8(maximum_name_length) || !fields.u8_prefixed(config.public_name) ||
        !fields.u16_prefixed(extensions) || !fields.empty()) {
      error = "malformed ECHConfig contents";
      return false;
    }
    if (config.public_key.empty() || cipher_suites.size() < 4 || cipher_suites.size() % 4 != 0 || config.public_name.empty()) {
      error = "ECHConfig field out of range";
      return false;
    }

    config.encoded = start.substr(0, start.size() - reader.rest().size());
    out.push_back(config);
  }

  return true;
}

#if TS_USE_ECH

namespace
{
  DbgCtl dbg_ctl_ssl_ech{"ssl_ech"};

  /// DHKEM(X25519, HKDF-SHA256), the KEM RFC 9849 section 9 makes mandatory and the only one loaded.
  constexpr uint16_t KEM_X25519_HKDF_SHA256 = 0x0020;

  /// ECHClientHelloType (RFC 9849 section 5).
  constexpr uint8_t CLIENT_HELLO_OUTER = 0;
  constexpr uint8_t CLIENT_HELLO_INNER = 1;

  /// Marks a default context that holds ECH keys, so a ClientHello callback can tell. A context can
  /// outlive the Keys installed on it, through connections still using it, so the slot holds the
  /// address of a static marker instead of the Keys.
  int
  ctx_index()
  {
    static int const index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
  }

  int ctx_marker;

  /// Whether any context ever received ECH keys. Until then no connection can have had its ECH
  /// decrypted, which spares a connection that is blind tunneled the status call of the TLS library.
  std::atomic<bool> keys_installed{false};

  /// One RFC 9934 file: its private key and the ECHConfigs it decrypts.
  struct KeyFile {
    scoped_PKEY               key;
    std::string               list;
    std::vector<ParsedConfig> configs;
  };

  /// Note an Error in @a errata, which reaches only the reload task's log, and in diags.log as well.
  template <typename... Args>
  void
  note_error(swoc::Errata &errata, swoc::TextView fmt, Args &&...args)
  {
    std::string text;
    swoc::bwprint(text, fmt, std::forward<Args>(args)...);
    Error("%s", text.c_str());
    errata.note(ERRATA_ERROR, "{}", text);
    // Any error the TLS library queued for the failure would otherwise surface on a later operation
    // of this thread.
    ERR_clear_error();
  }

  /** Parse @a text, the contents of an RFC 9934 file, into @a out.
        @return an empty string on success, or why the file cannot be used.
     */
  std::string
  read_key_file(std::string const &text, KeyFile &out)
  {
    BIO *bio = BIO_new_mem_buf(text.data(), static_cast<int>(text.size()));
    if (bio == nullptr) {
      return "out of memory";
    }

    std::string reason;
    // A key file is never encrypted; the callback keeps OpenSSL from prompting for a password.
    out.key.reset(PEM_read_bio_PrivateKey(bio, nullptr, [](char *, int, int, void *) -> int { return 0; }, nullptr));

    char          *name   = nullptr;
    char          *header = nullptr;
    unsigned char *data   = nullptr;
    long           len    = 0;

    if (!out.key) {
      reason = "no PRIVATE KEY";
    } else if (EVP_PKEY_id(out.key.get()) != EVP_PKEY_X25519) {
      reason = "the private key is not X25519";
    } else if (!PEM_read_bio(bio, &name, &header, &data, &len) || std::string_view{name} != "ECHCONFIG") {
      reason = "no ECHCONFIG after the private key";
    } else {
      out.list.assign(reinterpret_cast<char const *>(data), static_cast<size_t>(len));
      parse_config_list(out.list, out.configs, reason);
    }

    OPENSSL_free(name);
    OPENSSL_free(header);
    OPENSSL_free(data);
    BIO_free(bio);
    ERR_clear_error();

    if (!reason.empty()) {
      return reason;
    }

    std::array<uint8_t, 32> public_key{};
    size_t                  public_key_len = public_key.size();
    if (!EVP_PKEY_get_raw_public_key(out.key.get(), public_key.data(), &public_key_len)) {
      return "cannot read the X25519 public key";
    }
    std::string_view const key_view{reinterpret_cast<char const *>(public_key.data()), public_key_len};

    // RFC 9934 requires one matching ECHConfig. The others would be loaded without a key: OpenSSL
    // would still pick one by config_id and fail to decrypt, so they are refused instead.
    for (auto const &config : out.configs) {
      if (config.kem_id != KEM_X25519_HKDF_SHA256 || config.public_key != key_view) {
        return "an ECHConfig does not match the private key";
      }
    }

    return {};
  }
} // namespace

std::shared_ptr<Keys>
Keys::load(std::vector<std::string> const &paths, swoc::Errata &errata)
{
  if (paths.empty()) {
    return nullptr;
  }

  auto                              keys = std::make_shared<Keys>();
  std::array<std::string_view, 256> config_keys{};
  std::vector<KeyFile>              files(paths.size());
  std::vector<std::string>          texts(paths.size());
  ts::PostScript                    cleanse_texts([&texts]() -> void {
    for (auto &text : texts) {
      OPENSSL_cleanse(text.data(), text.size());
    }
                     });

  for (size_t i = 0; i < paths.size(); ++i) {
    std::error_code ec;
    texts[i] = swoc::file::load(swoc::file::path(paths[i]), ec);
    if (ec) {
      note_error(errata, "ECH key file {} cannot be read: {}", paths[i], ec.message());
      return nullptr;
    }
    if (auto reason = read_key_file(texts[i], files[i]); !reason.empty()) {
      note_error(errata, "ECH key file {}: {}", paths[i], reason);
      return nullptr;
    }
    for (auto const &config : files[i].configs) {
      // OpenSSL decrypts only with the first entry whose config_id matches, so a config_id shared by
      // two keys would leave the later key unused. One key may carry several ECHConfigs with the
      // same config_id, for instance with different public names (RFC 9849 section 7.1).
      auto &key = config_keys[config.config_id];
      if (!key.empty() && key != config.public_key) {
        note_error(errata, "ECH key file {}: config_id {} is already used by another key; regenerate the key", paths[i],
                   config.config_id);
        return nullptr;
      }
      key = config.public_key;
      keys->_public_names.emplace_back(config.public_name);
      keys->_fingerprint.push_back(i == 0 ? '1' : '0');
      keys->_fingerprint.append(config.encoded);
    }
  }

#if HAVE_SSL_CTX_SET1_ECH_KEYS
  keys->_keys = SSL_ECH_KEYS_new();
  if (keys->_keys == nullptr) {
    note_error(errata, "cannot allocate ECH keys");
    return nullptr;
  }
  for (size_t i = 0; i < files.size(); ++i) {
    std::array<uint8_t, 32>                                     private_key{};
    size_t                                                      private_key_len = private_key.size();
    std::unique_ptr<EVP_HPKE_KEY, decltype(&EVP_HPKE_KEY_free)> hpke_key{EVP_HPKE_KEY_new(), &EVP_HPKE_KEY_free};

    if (!EVP_PKEY_get_raw_private_key(files[i].key.get(), private_key.data(), &private_key_len) || hpke_key == nullptr ||
        !EVP_HPKE_KEY_init(hpke_key.get(), EVP_hpke_x25519_hkdf_sha256(), private_key.data(), private_key_len)) {
      OPENSSL_cleanse(private_key.data(), private_key.size());
      note_error(errata, "ECH key file {}: the private key cannot be used for HPKE", paths[i]);
      return nullptr;
    }
    OPENSSL_cleanse(private_key.data(), private_key.size());

    for (auto const &config : files[i].configs) {
      if (!SSL_ECH_KEYS_add(keys->_keys, i == 0, reinterpret_cast<uint8_t const *>(config.encoded.data()), config.encoded.size(),
                            hpke_key.get())) {
        note_error(errata, "ECH key file {}: the TLS library refused an ECHConfig", paths[i]);
        return nullptr;
      }
    }
  }
#elif HAVE_SSL_CTX_SET1_ECHSTORE
  keys->_store = OSSL_ECHSTORE_new(nullptr, nullptr);
  if (keys->_store == nullptr) {
    note_error(errata, "cannot allocate ECH keys");
    return nullptr;
  }
  for (size_t i = 0; i < files.size(); ++i) {
    BIO *bio = BIO_new_mem_buf(texts[i].data(), static_cast<int>(texts[i].size()));
    int  ok  = bio != nullptr && OSSL_ECHSTORE_read_pem(keys->_store, bio, i == 0 ? OSSL_ECH_FOR_RETRY : OSSL_ECH_NO_RETRY);
    BIO_free(bio);
    if (!ok) {
      note_error(errata, "ECH key file {}: the TLS library refused it", paths[i]);
      return nullptr;
    }
  }
#endif

  Dbg(dbg_ctl_ssl_ech, "loaded %zu ECH key files, %zu ECHConfigs", paths.size(), keys->_public_names.size());
  return keys;
}

Keys::~Keys()
{
#if HAVE_SSL_CTX_SET1_ECH_KEYS
  SSL_ECH_KEYS_free(_keys);
#elif HAVE_SSL_CTX_SET1_ECHSTORE
  OSSL_ECHSTORE_free(_store);
#endif
}

bool
Keys::install(SSL_CTX *ctx) const
{
  // The marker goes on first, so that a context never decrypts ECH while the ClientHello callback
  // believes it holds no keys, and comes off again when the keys cannot be installed. A negative
  // index would abort inside the TLS library.
  if (ctx_index() < 0 || SSL_CTX_set_ex_data(ctx, ctx_index(), &ctx_marker) != 1) {
    return false;
  }
#if HAVE_SSL_CTX_SET1_ECH_KEYS
  bool const installed = SSL_CTX_set1_ech_keys(ctx, _keys) == 1;
#elif HAVE_SSL_CTX_SET1_ECHSTORE
  bool const installed = SSL_CTX_set1_echstore(ctx, _store) == 1;
#endif
  if (!installed) {
    // Clearing a slot that was just set cannot fail in a way that matters: the context is rejected.
    static_cast<void>(SSL_CTX_set_ex_data(ctx, ctx_index(), nullptr));
    return false;
  }
  keys_installed.store(true, std::memory_order_relaxed);
  return true;
}

bool
accepted(SSL *ssl)
{
  if (!keys_installed.load(std::memory_order_relaxed)) {
    return false;
  }
#if HAVE_SSL_CTX_SET1_ECH_KEYS
  return SSL_ech_accepted(ssl) == 1;
#elif HAVE_SSL_CTX_SET1_ECHSTORE
  char *inner = nullptr;
  char *outer = nullptr;

  // A status that is neither accepted nor declined leaves an error behind, which would otherwise be
  // reported as this connection's error.
  ERR_set_mark();
  int const status = SSL_ech_get1_status(ssl, &inner, &outer);
  ERR_pop_to_mark();
  OPENSSL_free(inner);
  OPENSSL_free(outer);
  // BAD_NAME is an accepted ECH whose client certificate failed verification.
  return status == SSL_ECH_STATUS_SUCCESS || status == SSL_ECH_STATUS_BAD_NAME;
#endif
}

bool
on_client_hello(SSL *ssl, TLSSNISupport::ClientHello &ch)
{
  uint8_t const *ext     = nullptr;
  size_t         ext_len = 0;

  if (ch.getExtension(EXTENSION_TYPE, &ext, &ext_len) != 1 || ext_len == 0) {
    return true;
  }
  // Without keys the libraries act as a split-mode backend for an inner extension, which is left
  // in place, and an outer extension is only GREASE or a stale advertisement worth no count.
  if (ctx_index() < 0 || SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), ctx_index()) == nullptr) {
    return true;
  }

  switch (ext[0]) {
  case CLIENT_HELLO_OUTER:
    // Either GREASE or a key ATS does not hold; the two look the same.
    Metrics::Counter::increment(ssl_rsb.total_ech_not_accepted);
    return true;
  case CLIENT_HELLO_INNER:
    if (accepted(ssl)) {
      Metrics::Counter::increment(ssl_rsb.total_ech_accepted);
      return true;
    }
    Dbg(dbg_ctl_ssl_ech, "refusing an inner ECH extension received directly");
    return false;
  default:
    // RFC 9849 section 7 requires illegal_parameter. BoringSSL would refuse the type only later, and
    // with decode_error.
    Dbg(dbg_ctl_ssl_ech, "refusing an ECH extension of unknown type %u", ext[0]);
    return false;
  }
}

void
on_quic_peer_close(uint64_t error_code)
{
  if (is_quic_ech_required(error_code)) {
    Metrics::Counter::increment(ssl_rsb.user_agent_ech_required);
  }
}

#else // TS_USE_ECH

std::shared_ptr<Keys>
Keys::load(std::vector<std::string> const &paths, swoc::Errata &errata)
{
  if (!paths.empty()) {
    Error("proxy.config.ssl.server.ech.filename is set, but the TLS library has no ECH support");
    errata.note(ERRATA_ERROR, "proxy.config.ssl.server.ech.filename is set, but the TLS library has no ECH support");
  }
  return nullptr;
}

Keys::~Keys() = default;

bool
Keys::install(SSL_CTX *) const
{
  return false;
}

bool
accepted(SSL *)
{
  return false;
}

bool
on_client_hello(SSL *, TLSSNISupport::ClientHello &)
{
  return true;
}

void
on_quic_peer_close(uint64_t)
{
}

#endif // TS_USE_ECH
} // namespace TLSECH
