/** @file

  A RAM cache split into parts that are locked separately.

  @section license License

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

#include "P_RamCache.h"
#include "tscore/CryptoHash.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace
{

// Enough that a thread rarely finds the part it needs locked. More would leave less space in each for large objects.
constexpr int64_t MAX_PARTS = 16;
// Room for several of the largest fragments, so that one does not push out everything else in its part.
constexpr int64_t MIN_PART_BYTES = 32 * 1024 * 1024;

/// Sends each key to one of several caches, which each have a lock and an equal share of the space.
class RamCacheSplit : public RamCache
{
public:
  explicit RamCacheSplit(RamCache *(*make_part)()) : _make_part(make_part) {}

  void
  init(int64_t max_bytes, StripeSM *stripe) override
  {
    int64_t const count = std::clamp<int64_t>(max_bytes / MIN_PART_BYTES, 1, MAX_PARTS);
    for (int64_t i = 0; i < count; ++i) {
      _parts.emplace_back(_make_part())->init(max_bytes / count, stripe);
    }
  }

  int
  get(CryptoHash *key, Ptr<IOBufferData> *ret_data, uint64_t auxkey) override
  {
    return _parts.empty() ? 0 : _part_for(key).get(key, ret_data, auxkey);
  }

  int
  put(CryptoHash *key, IOBufferData *data, uint32_t len, bool copy, uint64_t auxkey) override
  {
    return _parts.empty() ? 0 : _part_for(key).put(key, data, len, copy, auxkey);
  }

  int
  fixup(const CryptoHash *key, uint64_t old_auxkey, uint64_t new_auxkey) override
  {
    return _parts.empty() ? 0 : _part_for(key).fixup(key, old_auxkey, new_auxkey);
  }

  int64_t
  size() const override
  {
    int64_t total = 0;
    for (auto const &part : _parts) {
      total += part->size();
    }
    return total;
  }

private:
  RamCache &
  _part_for(const CryptoHash *key) const
  {
    // The parts choose their hash buckets by slice32(3), so this must not, or each part would only use some of its buckets.
    return *_parts[key->slice32(2) % _parts.size()];
  }

  RamCache *(*_make_part)();
  std::vector<std::unique_ptr<RamCache>> _parts; ///< Empty until @c init(), which is not called if the volume has no RAM cache.
};

} // namespace

RamCache *
new_RamCacheSplit(RamCache *(*make_part)())
{
  return new RamCacheSplit(make_part);
}
