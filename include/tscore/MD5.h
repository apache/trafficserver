/** @file

  MD5 support class.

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

#include "tscore/ink_config.h"
#include "tscore/CryptoHash.h"
#include "tsutil/Digest.h"

#include <cstddef>
#include <type_traits>
#if HAVE_INLINE_EVP_MD_CTX
#include <openssl/evp.h>
#endif

#if HAVE_INLINE_EVP_MD_CTX
/// Hashes in a context held by value, which never allocates because the TLS library keeps the hash state inline.
class MD5InlineContext : public ts::CryptoContext::Hasher
{
public:
  MD5InlineContext()
  {
    EVP_MD_CTX_init(&_ctx);
    _is_valid = EVP_DigestInit_ex(&_ctx, EVP_md5(), nullptr) == 1;
  }

  ~MD5InlineContext() override { EVP_MD_CTX_cleanup(&_ctx); }

  MD5InlineContext(const MD5InlineContext &)            = delete;
  MD5InlineContext &operator=(const MD5InlineContext &) = delete;

  /// Update the hash with @a data of @a length bytes.
  bool
  update(void const *data, int length) override
  {
    return _is_valid && EVP_DigestUpdate(&_ctx, data, static_cast<size_t>(length)) == 1;
  }

  /// Finalize and extract the @a hash.
  bool
  finalize(CryptoHash &hash) override
  {
    static_assert(sizeof(hash.u8) >= ts::digest_size(ts::DigestAlgorithm::MD5));
    bool const result = _is_valid && EVP_DigestFinal_ex(&_ctx, hash.u8, nullptr) == 1;

    _is_valid = false; // Finalizing ends the hash, as it does for ts::Digest.
    return result;
  }

private:
  EVP_MD_CTX _ctx;
  bool       _is_valid = false; ///< Whether the context initialized.
};
#endif

/// Hashes in a context taken from the per-thread pool of ts::Digest.
class MD5PooledContext : public ts::CryptoContext::Hasher
{
public:
  MD5PooledContext() : _digest(ts::DigestAlgorithm::MD5) {}

  /// Update the hash with @a data of @a length bytes.
  bool
  update(void const *data, int length) override
  {
    return _digest.update(data, static_cast<size_t>(length));
  }

  /// Finalize and extract the @a hash.
  bool
  finalize(CryptoHash &hash) override
  {
    static_assert(sizeof(hash.u8) >= ts::digest_size(ts::DigestAlgorithm::MD5));
    return _digest.finalize(hash.u8);
  }

private:
  ts::Digest _digest;
};

#if HAVE_INLINE_EVP_MD_CTX
// A context too large or too strictly aligned for the room CryptoContext reserves falls back to the pool instead of
// breaking the build.
using MD5Context = std::conditional_t<sizeof(MD5InlineContext) <= ts::CryptoContext::OBJ_SIZE &&
                                        alignof(MD5InlineContext) <= alignof(std::max_align_t),
                                      MD5InlineContext, MD5PooledContext>;
#else
using MD5Context = MD5PooledContext;
#endif

using INK_MD5 = CryptoHash;
