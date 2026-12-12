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

#include "iocore/net/quic/QUICStreamAdapter.h"

#include <algorithm>

Ptr<IOBufferBlock>
QUICStreamAdapter::read(size_t len)
{
  return this->_read(len);
}

int
QUICStreamAdapter::peek(iovec *iov, int max_iov, size_t len, size_t &bytes)
{
  this->_peek_blocks = nullptr;
  return this->_peek(iov, max_iov, len, bytes);
}

int
QUICStreamAdapter::_peek(iovec *iov, int max_iov, size_t len, size_t &bytes)
{
  this->_peek_blocks = this->_read(len);

  int count = 0;
  bytes     = 0;
  for (IOBufferBlock *b = this->_peek_blocks.get(); b != nullptr && count < max_iov && bytes < len; b = b->next.get()) {
    size_t const take = std::min(static_cast<size_t>(b->size()), len - bytes);
    if (take == 0) {
      continue;
    }
    iov[count++]  = {b->start(), take};
    bytes        += take;
  }
  return count;
}

void
QUICStreamAdapter::consume(size_t len)
{
  this->_peek_blocks = nullptr;
  this->_consume(len);
  this->_stream.on_read();
}
