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

#include "tscore/CryptoHash.h"
#include "tsutil/Digest.h"

class MD5Context : public ts::CryptoContext::Hasher
{
public:
  MD5Context() : _digest(ts::DigestAlgorithm::MD5) {}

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

using INK_MD5 = CryptoHash;
