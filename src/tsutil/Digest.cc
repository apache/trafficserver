/** @file

  Message digest and HMAC computation without per-operation allocation.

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

#include "tsutil/Digest.h"
#include "tscore/ink_config.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/opensslv.h>

#include <array>
#include <atomic>
#include <mutex>
#include <vector>

// BoringSSL and AWS-LC report an OpenSSL 1.1.1 version number, and keep the pre-provider API.
#if OPENSSL_VERSION_NUMBER >= 0x30000000L && !defined(OPENSSL_IS_BORINGSSL) && !defined(OPENSSL_IS_AWSLC)
#define TS_DIGEST_USE_PROVIDERS 1
#include <openssl/core_names.h>
#include <openssl/params.h>
#include <openssl/provider.h>
#else
#define TS_DIGEST_USE_PROVIDERS 0
#endif

namespace ts
{
namespace
{
  constexpr size_t
  index_of(DigestAlgorithm algorithm)
  {
    return static_cast<size_t>(algorithm);
  }

  /// Bumped by digest_algorithms_reload() so pooled contexts built from older algorithm handles are discarded.
  std::atomic<uint32_t> algorithm_generation{0};

  /** The generation a context acquired now belongs to.

      Read before the algorithm handle, so that a reload in between can only mark a new context as older than it is,
      which discards it needlessly, and never newer, which would let it outlive its handle.
   */
  uint32_t
  current_generation()
  {
    return algorithm_generation.load(std::memory_order_acquire);
  }

#if TS_DIGEST_USE_PROVIDERS
  constexpr std::array<char const *, DIGEST_ALGORITHM_COUNT> DIGEST_NAMES = {"MD5", "SHA1", "SHA256", "SHA512"};

  // Algorithm handles are fetched once and kept for the life of the process. A reload swaps in new handles, but a
  // thread may still be about to initialize a context from an old one, so replaced handles are retired, never freed.
  std::array<std::atomic<EVP_MD *>, DIGEST_ALGORITHM_COUNT> digest_handles{};
  std::atomic<EVP_MAC *>                                    hmac_handle{nullptr};
  // Serializes filling an empty slot with a reload, so a handle fetched under the old provider configuration cannot be
  // stored after the reload has run, and guards the retired lists. Operations take it only when a slot is empty.
  std::mutex handle_mutex;
  // Intentionally never destroyed, so retired handles stay reachable through process exit.
  auto *const retired_digests = new std::vector<EVP_MD *>;
  auto *const retired_macs    = new std::vector<EVP_MAC *>;

  /// A library context with only the default provider, for digests the process's provider configuration lacks.
  OSSL_LIB_CTX *
  fallback_library()
  {
    // Never freed: digest handles fetched from it are kept for the life of the process.
    static OSSL_LIB_CTX *const library = [] {
      OSSL_LIB_CTX *created = OSSL_LIB_CTX_new();

      if (created != nullptr && OSSL_PROVIDER_load(created, "default") == nullptr) {
        OSSL_LIB_CTX_free(created);
        created = nullptr;
      }
      return created;
    }();
    return library;
  }

  EVP_MD *
  fetch_digest(DigestAlgorithm algorithm)
  {
    char const *name = DIGEST_NAMES[index_of(algorithm)];
    EVP_MD     *md   = EVP_MD_fetch(nullptr, name, nullptr);

    // MD5 keys the cache and must work under any provider configuration, including one that loads only the FIPS and
    // base providers: a cache keyed with a failed digest would map every object to the same key. So it comes from a
    // non-FIPS provider the process loaded, or failing that the default provider in a private library context. The
    // other algorithms are FIPS approved and come only from the process's configuration.
    if (md == nullptr && algorithm == DigestAlgorithm::MD5) {
      md = EVP_MD_fetch(nullptr, name, "-fips");
    }
    if (md == nullptr && algorithm == DigestAlgorithm::MD5) {
      if (OSSL_LIB_CTX *library = fallback_library(); library != nullptr) {
        md = EVP_MD_fetch(library, name, nullptr);
      }
    }
    return md;
  }

  EVP_MD const *
  get_digest(DigestAlgorithm algorithm)
  {
    auto   &slot = digest_handles[index_of(algorithm)];
    EVP_MD *md   = slot.load(std::memory_order_acquire);

    if (md == nullptr) {
      std::lock_guard<std::mutex> lock{handle_mutex};

      md = slot.load(std::memory_order_acquire);
      if (md == nullptr) {
        md = fetch_digest(algorithm);
        slot.store(md, std::memory_order_release);
      }
    }
    return md;
  }

  EVP_MAC *
  get_hmac()
  {
    EVP_MAC *mac = hmac_handle.load(std::memory_order_acquire);

    if (mac == nullptr) {
      std::lock_guard<std::mutex> lock{handle_mutex};

      mac = hmac_handle.load(std::memory_order_acquire);
      if (mac == nullptr) {
        mac = EVP_MAC_fetch(nullptr, OSSL_MAC_NAME_HMAC, nullptr);
        hmac_handle.store(mac, std::memory_order_release);
      }
    }
    return mac;
  }
#else
  EVP_MD const *
  get_digest(DigestAlgorithm algorithm)
  {
    switch (algorithm) {
    case DigestAlgorithm::MD5:
      return EVP_md5();
    case DigestAlgorithm::SHA1:
      return EVP_sha1();
    case DigestAlgorithm::SHA256:
      return EVP_sha256();
    case DigestAlgorithm::SHA512:
      return EVP_sha512();
    }
    return nullptr;
  }
#endif

  void
  free_digest_context(void *ctx)
  {
    EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(ctx));
  }

  // A null key would mean "keep the previous key" to the TLS library, which would leak a pooled context's old key
  // into the next HMAC, so an empty key is always passed as a non-null pointer.
  constexpr unsigned char EMPTY_KEY[1] = {0};

  /// Replace the key in @a ctx with an empty one, so the context holds no secret while idle. Returns @c false if the
  /// TLS library refuses, in which case @a ctx must not be pooled.
  bool
  clear_mac_key(void *ctx)
  {
#if TS_DIGEST_USE_PROVIDERS
    return EVP_MAC_init(static_cast<EVP_MAC_CTX *>(ctx), EMPTY_KEY, 0, nullptr) == 1;
#else
    return HMAC_Init_ex(static_cast<HMAC_CTX *>(ctx), EMPTY_KEY, 0, nullptr, nullptr) == 1;
#endif
  }

  /** Whether idle MAC contexts may be pooled with this TLS library.

      OpenSSL 3.0.0 through 3.0.2 leak the previous key whenever an HMAC context that was last keyed with an empty key
      is keyed again (fixed in 3.0.3 by openssl/openssl@4f675d8c60), which clearing the key before pooling would hit on
      every HMAC. The runtime version decides, since distributions update the library apart from the headers ATS was
      built against. No CI job runs those releases; Ubuntu 22.04 ships 3.0.2.
   */
  bool
  can_pool_mac_contexts()
  {
#if TS_DIGEST_USE_PROVIDERS
    static bool const can_pool = OpenSSL_version_num() >= 0x30000030L;
    return can_pool;
#else
    return true;
#endif
  }

  void
  free_mac_context(void *ctx)
  {
#if TS_DIGEST_USE_PROVIDERS
    EVP_MAC_CTX_free(static_cast<EVP_MAC_CTX *>(ctx));
#else
    HMAC_CTX_free(static_cast<HMAC_CTX *>(ctx));
#endif
  }

  /** Per-thread cache of idle contexts, one free list per algorithm.

      Keeping lists per algorithm means a context is always re-initialized with the algorithm it last ran, which lets
      the TLS library reuse its internal state instead of reallocating it. A context released on a thread other than
      the one that acquired it simply joins the releasing thread's cache; the cap bounds how many such a thread keeps.
   */
  class ContextCache
  {
  public:
    explicit ContextCache(void (*destroy)(void *)) : _destroy(destroy) {}

    ~ContextCache()
    {
      for (auto &list : _idle) {
        for (auto const &entry : list) {
          _destroy(entry.ctx);
        }
      }
    }

    ContextCache(ContextCache const &)            = delete;
    ContextCache &operator=(ContextCache const &) = delete;

    /// Take an idle context for @a algorithm built in @a generation, or @c nullptr if there is none.
    void *
    take(DigestAlgorithm algorithm, uint32_t generation)
    {
      auto &list = _idle[index_of(algorithm)];

      while (!list.empty()) {
        Entry entry = list.back();
        list.pop_back();
        if (entry.generation == generation) {
          return entry.ctx;
        }
        _destroy(entry.ctx);
      }
      return nullptr;
    }

    /** Keep @a ctx, built in @a generation, for reuse with @a algorithm. It is destroyed instead if a reload has
        happened since it was built, since it may hold handles from the old configuration, or if the cache is full.
     */
    void
    give(DigestAlgorithm algorithm, void *ctx, uint32_t generation)
    {
      auto &list = _idle[index_of(algorithm)];

      if (generation != current_generation() || list.size() >= MAX_IDLE_PER_ALGORITHM) {
        _destroy(ctx);
        return;
      }
      if (list.capacity() == 0) {
        list.reserve(MAX_IDLE_PER_ALGORITHM);
      }
      list.push_back({ctx, generation});
    }

  private:
    /// More than enough for the contexts one thread has alive at once, including nested ones.
    static constexpr size_t MAX_IDLE_PER_ALGORITHM = 8;

    struct Entry {
      void    *ctx;
      uint32_t generation;
    };

    void (*_destroy)(void *);
    std::array<std::vector<Entry>, DIGEST_ALGORITHM_COUNT> _idle;
  };

  ContextCache &
  digest_cache()
  {
    thread_local ContextCache cache{free_digest_context};
    return cache;
  }

  ContextCache &
  mac_cache()
  {
    thread_local ContextCache cache{free_mac_context};
    return cache;
  }

  /// A digest context for @a algorithm initialized in @a generation, or @c nullptr if the algorithm is unavailable.
  EVP_MD_CTX *
  acquire_digest_context(DigestAlgorithm algorithm, uint32_t generation)
  {
    EVP_MD const *md = get_digest(algorithm);
    if (md == nullptr) {
      return nullptr;
    }

    auto *ctx = static_cast<EVP_MD_CTX *>(digest_cache().take(algorithm, generation));
    if (ctx == nullptr && (ctx = EVP_MD_CTX_new()) == nullptr) {
      return nullptr;
    }
#if TS_DIGEST_USE_PROVIDERS
    int const result = EVP_DigestInit_ex2(ctx, md, nullptr);
#else
    int const result = EVP_DigestInit_ex(ctx, md, nullptr);
#endif
    if (result != 1) {
      EVP_MD_CTX_free(ctx);
      return nullptr;
    }
    return ctx;
  }

  /// A MAC context for @a algorithm built in @a generation and keyed with @a key, or @c nullptr on failure.
  void *
  acquire_mac_context(DigestAlgorithm algorithm, uint32_t generation, void const *key, size_t key_length)
  {
    auto const *key_bytes = key != nullptr ? static_cast<unsigned char const *>(key) : EMPTY_KEY;

#if TS_DIGEST_USE_PROVIDERS
    auto *ctx = static_cast<EVP_MAC_CTX *>(mac_cache().take(algorithm, generation));
    if (ctx == nullptr) {
      EVP_MAC *mac = get_hmac();
      if (mac == nullptr || (ctx = EVP_MAC_CTX_new(mac)) == nullptr) {
        return nullptr;
      }
      // Setting the digest resolves it in the provider, so do it once per context rather than on every HMAC.
      OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char *>(DIGEST_NAMES[index_of(algorithm)]), 0),
        OSSL_PARAM_construct_end(),
      };
      if (EVP_MAC_CTX_set_params(ctx, params) != 1) {
        EVP_MAC_CTX_free(ctx);
        return nullptr;
      }
    }
    if (EVP_MAC_init(ctx, key_bytes, key_length, nullptr) != 1) {
      EVP_MAC_CTX_free(ctx);
      return nullptr;
    }
    return ctx;
#else
    EVP_MD const *md = get_digest(algorithm);
    if (md == nullptr) {
      return nullptr;
    }
    auto *ctx = static_cast<HMAC_CTX *>(mac_cache().take(algorithm, generation));
    if (ctx == nullptr && (ctx = HMAC_CTX_new()) == nullptr) {
      return nullptr;
    }
    if (HMAC_Init_ex(ctx, key_bytes, static_cast<int>(key_length), md, nullptr) != 1) {
      HMAC_CTX_free(ctx);
      return nullptr;
    }
    return ctx;
#endif
  }
} // namespace

void
digest_algorithms_reload()
{
#if TS_DIGEST_USE_PROVIDERS
  std::lock_guard<std::mutex> lock{handle_mutex};

  for (size_t i = 0; i < DIGEST_ALGORITHM_COUNT; ++i) {
    // Only algorithms already in use need a new handle; the rest are fetched on first use from the new configuration.
    if (digest_handles[i].load(std::memory_order_acquire) == nullptr) {
      continue;
    }
    // An algorithm the new configuration cannot supply leaves an empty slot, so later operations try the new
    // configuration again, and fail, rather than keep using a handle from the old one.
    EVP_MD *fresh = fetch_digest(static_cast<DigestAlgorithm>(i));
    if (EVP_MD *old = digest_handles[i].exchange(fresh, std::memory_order_acq_rel); old != nullptr) {
      retired_digests->push_back(old);
    }
  }
  if (hmac_handle.load(std::memory_order_acquire) != nullptr) {
    EVP_MAC *fresh = EVP_MAC_fetch(nullptr, OSSL_MAC_NAME_HMAC, nullptr);
    if (EVP_MAC *old = hmac_handle.exchange(fresh, std::memory_order_acq_rel); old != nullptr) {
      retired_macs->push_back(old);
    }
  }
  algorithm_generation.fetch_add(1, std::memory_order_acq_rel);
#endif
}

Digest::Digest(DigestAlgorithm algorithm)
  : _algorithm(algorithm), _generation(current_generation()), _ctx(acquire_digest_context(algorithm, _generation))
{
}

Digest::~Digest()
{
  release();
}

void
Digest::release()
{
  if (_ctx != nullptr) {
    digest_cache().give(_algorithm, _ctx, _generation);
    _ctx = nullptr;
  }
}

bool
Digest::update(void const *data, size_t length)
{
  if (_ctx == nullptr) {
    return false;
  }
  if (length == 0) {
    return true;
  }
  if (EVP_DigestUpdate(static_cast<EVP_MD_CTX *>(_ctx), data, length) != 1) {
    release();
    return false;
  }
  return true;
}

bool
Digest::finalize(uint8_t *out)
{
  if (_ctx == nullptr) {
    return false;
  }
  bool const result = EVP_DigestFinal_ex(static_cast<EVP_MD_CTX *>(_ctx), out, nullptr) == 1;
  release();
  return result;
}

bool
Digest::hash(DigestAlgorithm algorithm, void const *data, size_t length, uint8_t *out)
{
#if HAVE_INLINE_EVP_MD_CTX
  // EVP_Digest hashes in a context on the stack, which never allocates when the context holds its hash state inline, so
  // the pool would only add cost.
  EVP_MD const *md = get_digest(algorithm);

  return md != nullptr && EVP_Digest(data, length, out, nullptr, md, nullptr) == 1;
#else
  Digest digest{algorithm};

  return digest.update(data, length) && digest.finalize(out);
#endif
}

Hmac::Hmac(DigestAlgorithm algorithm, void const *key, size_t key_length)
  : _algorithm(algorithm), _generation(current_generation()), _ctx(acquire_mac_context(algorithm, _generation, key, key_length))
{
}

Hmac::~Hmac()
{
  release();
}

void
Hmac::release()
{
  if (_ctx != nullptr) {
    if (can_pool_mac_contexts() && clear_mac_key(_ctx)) {
      mac_cache().give(_algorithm, _ctx, _generation);
    } else {
      free_mac_context(_ctx);
    }
    _ctx = nullptr;
  }
}

bool
Hmac::update(void const *data, size_t length)
{
  if (_ctx == nullptr) {
    return false;
  }
  if (length == 0) {
    return true;
  }
#if TS_DIGEST_USE_PROVIDERS
  bool const ok = EVP_MAC_update(static_cast<EVP_MAC_CTX *>(_ctx), static_cast<unsigned char const *>(data), length) == 1;
#else
  bool const ok = HMAC_Update(static_cast<HMAC_CTX *>(_ctx), static_cast<unsigned char const *>(data), length) == 1;
#endif
  if (!ok) {
    release();
  }
  return ok;
}

bool
Hmac::finalize(uint8_t *out)
{
  if (_ctx == nullptr) {
    return false;
  }
#if TS_DIGEST_USE_PROVIDERS
  size_t     out_length = 0;
  bool const ok         = EVP_MAC_final(static_cast<EVP_MAC_CTX *>(_ctx), out, &out_length, digest_size(_algorithm)) == 1;
#else
  unsigned int out_length = 0;
  bool const   ok         = HMAC_Final(static_cast<HMAC_CTX *>(_ctx), out, &out_length) == 1;
#endif
  release();
  return ok && out_length == digest_size(_algorithm);
}

bool
Hmac::hash(DigestAlgorithm algorithm, void const *key, size_t key_length, void const *data, size_t length, uint8_t *out)
{
#if HAVE_INLINE_EVP_MD_CTX
  // As for Digest::hash, HMAC() uses a stack context that never allocates here. It clears the key from that context
  // before returning, so the pool's empty-key re-key is not needed either.
  EVP_MD const *md = get_digest(algorithm);
  if (md == nullptr) {
    return false;
  }

  auto const  *key_bytes  = key != nullptr ? static_cast<unsigned char const *>(key) : EMPTY_KEY;
  unsigned int out_length = 0;

  return HMAC(md, key_bytes, key_length, static_cast<unsigned char const *>(data), length, out, &out_length) != nullptr &&
         out_length == digest_size(algorithm);
#else
  Hmac hmac{algorithm, key, key_length};

  return hmac.update(data, length) && hmac.finalize(out);
#endif
}

} // namespace ts
