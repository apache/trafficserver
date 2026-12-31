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

#pragma once

#include <cstddef>
#include <cstdint>

/** Digest and HMAC computation backed by the TLS library's EVP interface.

    Caches EVP algorithm handles and reuses contexts per thread. Where the TLS library holds a context's hash state
    inline, as BoringSSL does, a context on the stack never allocates, so the one-shot @c Digest::hash and
    @c Hmac::hash use one instead of the pool.

    Algorithms come from the default library context, so a configured FIPS provider supplies every FIPS-approved
    digest. MD5, which the FIPS provider does not implement, comes from a non-FIPS provider instead: one the process
    has loaded if there is one, otherwise the default provider in a private library context. This keeps MD5 available
    for non-cryptographic uses such as cache keys whatever the provider configuration. HMACs get no such fallback.

    Objects are cheap to construct and are meant to be short lived; they are not thread safe, but any number of them
    may be alive at once on one thread.
 */
namespace ts
{
/// Digest algorithms available to @c Digest and @c Hmac.
enum class DigestAlgorithm : uint8_t {
  MD5,
  SHA1,
  SHA256,
  SHA512,
};

/// Number of @c DigestAlgorithm values, for tables indexed by algorithm.
inline constexpr size_t DIGEST_ALGORITHM_COUNT = 4;

/// Largest digest any @c DigestAlgorithm produces, in bytes.
inline constexpr size_t DIGEST_MAX_SIZE = 64;

/** Digest length of @a algorithm, in bytes.

    @param[in] algorithm The digest algorithm.
    @return The number of bytes @c Digest::finalize writes for @a algorithm.
 */
constexpr size_t
digest_size(DigestAlgorithm algorithm)
{
  switch (algorithm) {
  case DigestAlgorithm::MD5:
    return 16;
  case DigestAlgorithm::SHA1:
    return 20;
  case DigestAlgorithm::SHA256:
    return 32;
  case DigestAlgorithm::SHA512:
    return 64;
  }
  return 0;
}

/** Resolve every digest algorithm again from the current library configuration.

    Algorithms are resolved on first use. Call this after loading OpenSSL configuration that changes which provider
    implements them, such as a configuration file that loads the FIPS provider, so later digests use the new
    implementation. Safe to call while other threads compute digests.
 */
void digest_algorithms_reload();

/** An incremental message digest.

    The digest is computed by calling @c update any number of times and then @c finalize once. A digest that could not
    be initialized, for instance because the algorithm is not allowed by the active provider, is not valid, and every
    operation on it fails.
 */
class Digest
{
public:
  /** Start a digest.

      @param[in] algorithm The digest algorithm to compute.
   */
  explicit Digest(DigestAlgorithm algorithm);
  ~Digest();

  Digest(Digest const &)            = delete;
  Digest &operator=(Digest const &) = delete;

  /// @return @c true if the digest initialized and has not failed.
  bool
  is_valid() const
  {
    return _ctx != nullptr;
  }

  /** Add @a length bytes from @a data to the digest.

      @param[in] data The bytes to add. May be @c nullptr if @a length is 0.
      @param[in] length The number of bytes to add.
      @return @c true on success.
   */
  bool update(void const *data, size_t length);

  /** Complete the digest and write it to @a out.

      The digest can not be updated or finalized again afterward.

      @param[out] out Buffer receiving the digest. It must hold at least @c digest_size(algorithm) bytes.
      @return @c true on success.
   */
  bool finalize(uint8_t *out);

  /** Compute the digest of @a data in one call.

      @param[in] algorithm The digest algorithm to compute.
      @param[in] data The bytes to digest. May be @c nullptr if @a length is 0.
      @param[in] length The number of bytes to digest.
      @param[out] out Buffer receiving the digest. It must hold at least @c digest_size(algorithm) bytes.
      @return @c true on success.
   */
  static bool hash(DigestAlgorithm algorithm, void const *data, size_t length, uint8_t *out);

private:
  /// Release the context back to the pool, leaving the digest invalid.
  void release();

  DigestAlgorithm _algorithm;
  /// The algorithm generation @a _ctx was built in; a context from before a reload is not returned to the pool.
  uint32_t _generation;
  /// The pooled EVP_MD_CTX, or @c nullptr if the digest is not valid.
  void *_ctx = nullptr;
};

/** An incremental HMAC.

    Like @c Digest, but keyed. The key is copied into the underlying context, so it need not outlive construction,
    and is cleared from the context when the HMAC finishes, so idle pooled contexts hold no signing secrets.
 */
class Hmac
{
public:
  /** Start an HMAC.

      @param[in] algorithm The digest algorithm the HMAC is built on.
      @param[in] key The HMAC key. May be @c nullptr if @a key_length is 0.
      @param[in] key_length The key length in bytes.
   */
  Hmac(DigestAlgorithm algorithm, void const *key, size_t key_length);
  ~Hmac();

  Hmac(Hmac const &)            = delete;
  Hmac &operator=(Hmac const &) = delete;

  /// @return @c true if the HMAC initialized and has not failed.
  bool
  is_valid() const
  {
    return _ctx != nullptr;
  }

  /** Add @a length bytes from @a data to the HMAC.

      @param[in] data The bytes to add. May be @c nullptr if @a length is 0.
      @param[in] length The number of bytes to add.
      @return @c true on success.
   */
  bool update(void const *data, size_t length);

  /** Complete the HMAC and write it to @a out.

      The HMAC can not be updated or finalized again afterward.

      @param[out] out Buffer receiving the HMAC. It must hold at least @c digest_size(algorithm) bytes.
      @return @c true on success.
   */
  bool finalize(uint8_t *out);

  /** Compute the HMAC of @a data in one call.

      @param[in] algorithm The digest algorithm the HMAC is built on.
      @param[in] key The HMAC key. May be @c nullptr if @a key_length is 0.
      @param[in] key_length The key length in bytes.
      @param[in] data The bytes to authenticate. May be @c nullptr if @a length is 0.
      @param[in] length The number of bytes to authenticate.
      @param[out] out Buffer receiving the HMAC. It must hold at least @c digest_size(algorithm) bytes.
      @return @c true on success.
   */
  static bool hash(DigestAlgorithm algorithm, void const *key, size_t key_length, void const *data, size_t length, uint8_t *out);

private:
  /// Release the context back to the pool, leaving the HMAC invalid.
  void release();

  DigestAlgorithm _algorithm;
  /// The algorithm generation @a _ctx was built in; a context from before a reload is not returned to the pool.
  uint32_t _generation;
  /// The pooled MAC context (EVP_MAC_CTX on OpenSSL 3, HMAC_CTX otherwise), or @c nullptr if not valid.
  void *_ctx = nullptr;
};

} // namespace ts
