/** @file

  Catch based unit tests for QUICStream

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

#include "iocore/net/quic/QUICConnection.h"
#include "iocore/net/quic/QUICStream.h"
#include "iocore/net/quic/QUICStreamAdapter.h"
#include "iocore/net/quic/QUICStreamVCAdapter.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace
{

// Hands out a single fixed-size block of data as one contiguous run, tracking how much
// of it remains -- just enough surface for QUICStream::send_data() to exercise its
// budget, capacity and partial write accounting across multiple calls.
class BudgetTestAdapter : public QUICStreamAdapter
{
public:
  BudgetTestAdapter(QUICStream &stream, size_t total_len) : QUICStreamAdapter(stream), _total_len(total_len), _remaining(total_len)
  {
  }

  int64_t
  write(QUICOffset, const uint8_t *, uint64_t, bool) override
  {
    return 0;
  }
  bool
  is_eos() override
  {
    return true;
  }
  uint64_t
  unread_len() override
  {
    return _remaining;
  }
  uint64_t
  read_len() override
  {
    return 0;
  }
  uint64_t
  total_len() override
  {
    return _total_len;
  }
  void
  encourge_read() override
  {
  }
  void
  encourge_write() override
  {
  }
  void
  notify_eos() override
  {
  }

protected:
  Ptr<IOBufferBlock>
  _read(size_t len) override
  {
    // Like QUICStreamVCAdapter, hand out no block at all once everything has been read.
    if (_remaining == 0) {
      return Ptr<IOBufferBlock>();
    }
    len                      = std::min(len, _remaining);
    Ptr<IOBufferBlock> block = make_ptr<IOBufferBlock>(new_IOBufferBlock());
    block->alloc(iobuffer_size_to_index(std::max<size_t>(len, 1), BUFFER_SIZE_INDEX_128));
    block->fill(len);
    return block;
  }

  void
  _consume(size_t len) override
  {
    _remaining -= std::min(len, _remaining);
  }

private:
  size_t _total_len;
  size_t _remaining;
};

// Records what QUICStream::send_data() actually submits to the wire, and lets a test
// simulate connection-level flow control by capping how much of a write is "accepted".
// Its room shrinks by what each write takes, as a backend's does, unless refill_to is set.
class BudgetTestStreamIO : public QUICStreamIO
{
public:
  /// Takes @a accepted bytes out of the room, or, with refill_to set, gives the room back up to it, as a backend does
  /// that frees room by processing acknowledgements during the write.
  void
  took(size_t accepted)
  {
    if (refill_to > 0) {
      write_capacity = refill_to;
    } else if (write_capacity != std::numeric_limits<int64_t>::max()) {
      write_capacity -= std::min(write_capacity, static_cast<int64_t>(accepted));
    }
  }

  int64_t
  read_stream(QUICStreamId, uint8_t *, size_t, bool &, ErrorCode &) override
  {
    return 0;
  }
  bool
  stream_read_finished(QUICStreamId) override
  {
    return false;
  }
  int64_t
  stream_write_capacity(QUICStreamId) override
  {
    return write_capacity;
  }
  int64_t
  write_stream(QUICStreamId, uint8_t const *, size_t len, bool fin, ErrorCode &) override
  {
    last_requested_len = len;
    last_fin           = fin;
    size_t accepted    = std::min({len, accept_up_to, static_cast<size_t>(std::max<int64_t>(write_capacity, 0))});
    ++write_calls;
    total_accepted += accepted;
    took(accepted);
    // OpenSSL concludes the stream only when it takes every byte of a write that asks for it.
    if (fin && accepted == len) {
      ++fins_accepted;
    }
    return static_cast<int64_t>(accepted);
  }

  int64_t write_capacity     = std::numeric_limits<int64_t>::max();
  int64_t refill_to          = 0;
  size_t  accept_up_to       = std::numeric_limits<size_t>::max();
  size_t  last_requested_len = 0;
  bool    last_fin           = false;
  int     write_calls        = 0;
  size_t  total_accepted     = 0;
  int     fins_accepted      = 0;
};

// Hands out the unsent part of a fixed sequence of blocks as a chain from _read(), so that a stream write goes through
// the default QUICStreamAdapter::_peek() over several blocks, as a response's frames sit in separate blocks.
class ChainTestAdapter : public BudgetTestAdapter
{
public:
  ChainTestAdapter(QUICStream &stream, std::vector<size_t> sizes)
    : BudgetTestAdapter(stream, sum(sizes)), _sizes(std::move(sizes)), _left(sum(_sizes))
  {
  }

protected:
  Ptr<IOBufferBlock>
  _read(size_t len) override
  {
    Ptr<IOBufferBlock> head;
    IOBufferBlock     *tail = nullptr;
    size_t             skip = sum(_sizes) - _left;
    for (size_t size : _sizes) {
      if (len == 0) {
        break;
      }
      if (skip >= size) {
        skip -= size;
        continue;
      }
      size_t const take = std::min(size - skip, len);
      skip              = 0;
      auto *b           = new_IOBufferBlock();
      b->alloc(iobuffer_size_to_index(take, BUFFER_SIZE_INDEX_128));
      b->fill(take);
      if (tail == nullptr) {
        head = make_ptr<IOBufferBlock>(b);
      } else {
        tail->next = make_ptr<IOBufferBlock>(b);
      }
      tail  = b;
      len  -= take;
    }
    return head;
  }

  void
  _consume(size_t len) override
  {
    _left -= std::min(len, _left);
    BudgetTestAdapter::_consume(len);
  }

private:
  static size_t
  sum(std::vector<size_t> const &sizes)
  {
    size_t total = 0;
    for (size_t size : sizes) {
      total += size;
    }
    return total;
  }

  std::vector<size_t> _sizes;
  size_t              _left;
};

// Records the gather writes QUICStream::send_data() makes, accepting at most accept_up_to bytes of each.
class GatherTestStreamIO : public BudgetTestStreamIO
{
public:
  int64_t
  writev_stream(QUICStreamId, iovec const *iov, int iovcnt, bool fin, ErrorCode &) override
  {
    size_t len = 0;
    for (int i = 0; i < iovcnt; ++i) {
      len += iov[i].iov_len;
    }
    size_t const accepted = std::min({len, accept_up_to, static_cast<size_t>(std::max<int64_t>(write_capacity, 0))});
    ++writev_calls;
    last_iovcnt     = iovcnt;
    last_fin        = fin;
    total_accepted += accepted;
    took(accepted);
    if (fin && accepted == len) {
      ++fins_accepted;
    }
    return static_cast<int64_t>(accepted);
  }

  int writev_calls = 0;
  int last_iovcnt  = 0;
};

// Keeps the bytes each write_stream() call takes, so a test can compare what was sent with what was buffered, and can
// make one call fail. Writes reach it through QUICStreamIO's default writev_stream(), as with every backend.
class CapturingStreamIO : public BudgetTestStreamIO
{
public:
  int64_t
  write_stream(QUICStreamId id, uint8_t const *buf, size_t len, bool fin, ErrorCode &error_code) override
  {
    if (fail_on_call == write_calls + 1) {
      ++write_calls;
      return -1;
    }
    if (fin) {
      ++fin_requests;
    }
    int64_t const accepted = BudgetTestStreamIO::write_stream(id, buf, len, fin, error_code);
    data.append(reinterpret_cast<char const *>(buf), static_cast<size_t>(accepted));
    return accepted;
  }

  std::string data;
  int         fin_requests = 0; ///< Calls that asked for the FIN.
  int         fail_on_call = 0; ///< The write_stream() call, counting from 1, that fails; 0 for none.
};

// Counts the gather writes that reach CapturingStreamIO through the default writev_stream().
class CapturingGatherStreamIO : public CapturingStreamIO
{
public:
  int64_t
  writev_stream(QUICStreamId id, iovec const *iov, int iovcnt, bool fin, ErrorCode &error_code) override
  {
    ++writev_calls;
    return QUICStreamIO::writev_stream(id, iov, iovcnt, fin, error_code);
  }

  int writev_calls = 0;
};

// Counts the sends a stream asks its connection to schedule.
class SendCountingConnectionInfo : public QUICConnectionInfoProvider
{
public:
  QUICConnectionId
  peer_connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  QUICConnectionId
  original_connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  QUICConnectionId
  first_connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  QUICConnectionId
  retry_source_connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  QUICConnectionId
  initial_source_connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  QUICConnectionId
  connection_id() const override
  {
    return QUICConnectionId::ZERO();
  }
  std::string_view
  cids() const override
  {
    return {};
  }
  const QUICFiveTuple
  five_tuple() const override
  {
    return {};
  }
  uint32_t
  pmtu() const override
  {
    return 1200;
  }
  NetVConnectionContext_t
  direction() const override
  {
    return NET_VCONNECTION_IN;
  }
  bool
  is_closed() const override
  {
    return false;
  }
  bool
  is_at_anti_amplification_limit() const override
  {
    return false;
  }
  bool
  is_address_validation_completed() const override
  {
    return true;
  }
  bool
  is_handshake_completed() const override
  {
    return true;
  }
  QUICVersion
  negotiated_version() const override
  {
    return 1;
  }
  std::string_view
  negotiated_application_name() const override
  {
    return {};
  }
  void
  on_stream_updated() override
  {
    ++updates;
  }

  int updates = 0;
};

// A stream whose application writes through a QUICStreamVCAdapter, as an HTTP/3 transaction's response does, into a
// buffer of 128-byte blocks, so that a few KB span more blocks than one write carries.
struct VCAdapterStream {
  VCAdapterStream() : stream(&info, 0), adapter(stream)
  {
    stream.set_io_adapter(&adapter);
    buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_128);
    reader = buffer->alloc_reader();
  }
  ~VCAdapterStream() { free_MIOBuffer(buffer); }

  SendCountingConnectionInfo info;
  QUICStream                 stream;
  QUICStreamVCAdapter        adapter;
  MIOBuffer                 *buffer = nullptr;
  IOBufferReader            *reader = nullptr;
};

// A response body whose bytes differ from their neighbors, so that a reordered, repeated or skipped run shows.
std::string
make_body(size_t len)
{
  std::string body(len, '\0');
  for (size_t i = 0; i < len; ++i) {
    body[i] = static_cast<char>('a' + (i * 7 + i / 26) % 26);
  }
  return body;
}

} // namespace

TEST_CASE("QUICStream::send_data writes a chain of blocks in one gather write with the FIN")
{
  QUICStream         stream(nullptr, 0);
  ChainTestAdapter   adapter(stream, {2, 40, 1024});
  GatherTestStreamIO io;

  stream.set_io_adapter(&adapter);

  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1066);
  CHECK(io.writev_calls == 1);
  CHECK(io.write_calls == 0);
  CHECK(io.last_iovcnt == 3);
  CHECK(io.fins_accepted == 1);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStream::send_data resumes a partly written chain inside a block")
{
  QUICStream         stream(nullptr, 0);
  ChainTestAdapter   adapter(stream, {2, 40, 1024});
  GatherTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // The backend takes the first block and part of the second, so the FIN stays unsent.
  io.accept_up_to = 10;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 10);
  CHECK(io.fins_accepted == 0);
  CHECK(stream.has_data_to_send());

  // The rest of the second block and the third go in one write, with the FIN.
  io.accept_up_to = std::numeric_limits<size_t>::max();
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1056);
  CHECK(io.writev_calls == 2);
  CHECK(io.last_iovcnt == 2);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == 1066);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStream::send_data caps the retry after a partial write to the current event's budget")
{
  QUICStream         stream(nullptr, 0);
  BudgetTestAdapter  adapter(stream, 200 * 1024);
  BudgetTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // Event 1: generous budget, but the connection only accepts part of the write, so
  // most of the body is left for the next event.
  io.accept_up_to  = 100 * 1024;
  int64_t written1 = stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT);
  REQUIRE(written1 == 100 * 1024);

  // Event 2: contention spikes and the budget drops to the floor. The connection no
  // longer constrains writes, so if send_data() offered the rest of the body (100KB)
  // instead of capping to the new budget, this event would blow past
  // MIN_STREAM_SEND_BYTES_PER_EVENT.
  io.accept_up_to  = std::numeric_limits<size_t>::max();
  int64_t written2 = stream.send_data(io, QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT);

  CHECK(written2 == static_cast<int64_t>(QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT));
  CHECK(io.last_requested_len == QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT);
  CHECK(io.last_fin == false);
}

TEST_CASE("QUICStream::send_data sends the FIN with the last byte after the last block is partly accepted")
{
  constexpr size_t   body_size = QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT + 44 * 1024;
  QUICStream         stream(nullptr, 0);
  BudgetTestAdapter  adapter(stream, body_size);
  BudgetTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // The first event's budget ends before the last block.
  REQUIRE(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) ==
          static_cast<int64_t>(QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT));
  REQUIRE(io.fins_accepted == 0);

  SECTION("The rest is accepted on the next event")
  {
    // The last block asks for the FIN, but the stream takes only part of it.
    io.accept_up_to = 40 * 1024;
    CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 40 * 1024);
    CHECK(io.last_fin);
    CHECK(io.fins_accepted == 0);
    CHECK(stream.has_data_to_send());
  }

  SECTION("The stream takes nothing on one event, then the rest on the next")
  {
    io.accept_up_to = 40 * 1024;
    CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 40 * 1024);

    io.accept_up_to = 0;
    CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 0);
    CHECK(io.last_fin);
    CHECK(io.fins_accepted == 0);
    CHECK(stream.has_data_to_send());
  }

  io.accept_up_to = std::numeric_limits<size_t>::max();
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 4 * 1024);
  CHECK(io.last_fin);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == body_size);
  CHECK_FALSE(stream.has_data_to_send());

  // Nothing is left to send, the FIN included.
  int const writes_so_far = io.write_calls;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 0);
  CHECK(io.write_calls == writes_so_far);
  CHECK(io.fins_accepted == 1);
}

TEST_CASE("QUICStream::send_data caps the retry after a partial write to the stream's current write capacity")
{
  constexpr size_t   body_size = 100 * 1024;
  QUICStream         stream(nullptr, 0);
  BudgetTestAdapter  adapter(stream, body_size);
  BudgetTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // The whole body fits the stream's room, but the stream takes only part of it, so the
  // rest of the body, FIN included, waits for the next event.
  io.write_capacity = body_size;
  io.accept_up_to   = 40 * 1024;
  REQUIRE(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 40 * 1024);

  // Other streams have used most of the connection's room since then.
  io.write_capacity = 10 * 1024;
  io.accept_up_to   = std::numeric_limits<size_t>::max();
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 10 * 1024);
  CHECK(io.last_requested_len == 10 * 1024);
  CHECK_FALSE(io.last_fin);
  CHECK(io.fins_accepted == 0);

  // Once there is room again, the rest goes with the FIN.
  io.write_capacity = std::numeric_limits<int64_t>::max();
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 50 * 1024);
  CHECK(io.last_fin);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == body_size);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStream::send_data withholds the FIN when the capacity drops to one byte before a retry")
{
  // The configured send limits are ATS policy: OpenSSL grows its buffer to take whatever
  // it is offered, so only send_data() can hold a retry to the capacity.
  constexpr size_t   body_size = 32 * 1024;
  constexpr size_t   budget    = 256 * 1024;
  QUICStream         stream(nullptr, 0);
  BudgetTestAdapter  adapter(stream, body_size);
  BudgetTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // The whole body is the final block; the stream takes half of it.
  io.accept_up_to = 16 * 1024;
  REQUIRE(stream.send_data(io, budget) == 16 * 1024);

  // One byte of room is left when the rest is retried, though the stream would take it all.
  io.write_capacity = 1;
  io.accept_up_to   = std::numeric_limits<size_t>::max();
  CHECK(stream.send_data(io, budget) == 1);
  CHECK(io.last_requested_len == 1);
  CHECK_FALSE(io.last_fin);
  CHECK(io.fins_accepted == 0);
  CHECK(stream.has_data_to_send());

  io.write_capacity = std::numeric_limits<int64_t>::max();
  CHECK(stream.send_data(io, budget) == 16 * 1024 - 1);
  CHECK(io.last_fin);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == body_size);
}

TEST_CASE("QUICStreamIO::writev_stream hands each buffer to write_stream with the FIN on the last only")
{
  QUICStream        stream(nullptr, 0);
  ChainTestAdapter  adapter(stream, {2, 40, 1024});
  CapturingStreamIO io;

  stream.set_io_adapter(&adapter);

  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1066);
  CHECK(io.write_calls == 3);
  CHECK(io.fin_requests == 1);
  CHECK(io.last_fin);
  CHECK(io.fins_accepted == 1);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStreamIO::writev_stream stops at a buffer the stream takes only part of")
{
  QUICStream        stream(nullptr, 0);
  ChainTestAdapter  adapter(stream, {2, 40, 1024});
  CapturingStreamIO io;

  stream.set_io_adapter(&adapter);

  // The first buffer goes in whole, the second only in part, so the third is not offered.
  io.accept_up_to = 20;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 22);
  CHECK(io.write_calls == 2);
  CHECK(io.fin_requests == 0);
  CHECK(stream.has_data_to_send());

  io.accept_up_to = std::numeric_limits<size_t>::max();
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1044);
  CHECK(io.write_calls == 4);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == 1066);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStreamIO::writev_stream reports the bytes taken before a write fails, and a failure before any")
{
  QUICStream        stream(nullptr, 0);
  ChainTestAdapter  adapter(stream, {2, 40});
  CapturingStreamIO io;

  stream.set_io_adapter(&adapter);

  // The second buffer fails after the first went in: the first counts as sent, and is not sent again.
  io.fail_on_call = 2;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 2);
  CHECK(io.fins_accepted == 0);
  CHECK(stream.has_data_to_send());

  // The next write fails at once: nothing is sent or consumed.
  io.fail_on_call = 3;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 0);
  CHECK(stream.has_data_to_send());

  io.fail_on_call = 0;
  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 40);
  CHECK(io.fins_accepted == 1);
  CHECK(io.total_accepted == 42);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStreamIO::writev_stream sends only the FIN when it has no buffers")
{
  CapturingStreamIO       io;
  QUICStreamIO::ErrorCode error_code = 0;

  CHECK(io.writev_stream(0, nullptr, 0, false, error_code) == 0);
  CHECK(io.write_calls == 0);

  CHECK(io.writev_stream(0, nullptr, 0, true, error_code) == 0);
  CHECK(io.write_calls == 1);
  CHECK(io.fins_accepted == 1);
}

TEST_CASE("QUICStream::send_data goes on in the same event after a write that used all its buffers")
{
  QUICStream         stream(nullptr, 0);
  ChainTestAdapter   adapter(stream, std::vector<size_t>(QUICStream::MAX_SEND_BUFFERS + 4, 100));
  GatherTestStreamIO io;

  stream.set_io_adapter(&adapter);

  CHECK(stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == (QUICStream::MAX_SEND_BUFFERS + 4) * 100);
  CHECK(io.writev_calls == 2);
  CHECK(io.last_iovcnt == 4);
  CHECK(io.fins_accepted == 1);
  CHECK_FALSE(stream.has_data_to_send());
}

TEST_CASE("QUICStreamVCAdapter sends the buffered response from the reader's position, in order")
{
  VCAdapterStream         s;
  CapturingGatherStreamIO io;
  std::string const       body = make_body(3000);

  // The reader starts inside the first block, as it does once part of a block was sent.
  s.buffer->write("0123456789", 10);
  s.buffer->write(body.data(), body.size());
  s.reader->consume(10);
  REQUIRE(s.reader->start_offset == 10);
  VIO *vio = s.adapter.do_io_write(nullptr, body.size(), s.reader);

  SECTION("in one event")
  {
    // 3,010 bytes of 128-byte blocks are more than one write's buffers.
    CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == static_cast<int64_t>(body.size()));
    CHECK(io.writev_calls >= 2);
  }

  SECTION("in pieces that end inside blocks")
  {
    // The backend has room for 1,000 bytes on each of the first two events.
    io.write_capacity = 1000;
    CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1000);
    CHECK(io.fins_accepted == 0);
    CHECK(vio->ndone == 1000);
    io.write_capacity = 1000;
    CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1000);
    io.write_capacity = std::numeric_limits<int64_t>::max();
    CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1000);
  }

  CHECK(io.data == body);
  CHECK(io.fins_accepted == 1);
  CHECK(vio->ndone == static_cast<int64_t>(body.size()));
  CHECK(s.reader->read_avail() == 0);
  CHECK_FALSE(s.stream.has_data_to_send());
}

TEST_CASE("QUICStreamVCAdapter sends no more than a bounded reader lets it read")
{
  VCAdapterStream         s;
  CapturingGatherStreamIO io;
  std::string const       body = make_body(3000);

  // The reader may read 1,000 of the 3,000 buffered bytes. They span fewer blocks than one write carries, so a write
  // that ignored the limit would offer more.
  s.buffer->write(body.data(), body.size());
  s.reader->size_limit = 1000;
  VIO *vio             = s.adapter.do_io_write(nullptr, 1000, s.reader);

  CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 1000);
  CHECK(io.data == body.substr(0, 1000));
  CHECK(io.fins_accepted == 1);
  CHECK(vio->ndone == 1000);
  CHECK_FALSE(s.stream.has_data_to_send());
}

TEST_CASE("QUICStreamVCAdapter holds the block a write points into until the write is consumed")
{
  VCAdapterStream s;

  s.buffer->write("0123456789", 10);
  s.adapter.do_io_write(nullptr, 10, s.reader);
  IOBufferBlock *block = s.reader->get_current_block();
  int const      refs  = block->refcount();

  iovec  iov[1];
  size_t bytes = 0;
  REQUIRE(s.adapter.peek(iov, 1, 10, bytes) == 1);
  CHECK(bytes == 10);
  CHECK(block->refcount() == refs + 1);

  s.adapter.consume(0);
  CHECK(block->refcount() == refs);
}

TEST_CASE("QUICStreamVCAdapter keeps the block a write points into after the application frees its buffer")
{
  VCAdapterStream s;

  s.buffer->write("0123456789", 10);
  s.adapter.do_io_write(nullptr, 10, s.reader);
  Ptr<IOBufferBlock> const probe(s.reader->get_current_block());
  iovec                    iov[1];
  size_t                   bytes = 0;
  REQUIRE(s.adapter.peek(iov, 1, 10, bytes) == 1);

  // The application closes its side and frees its buffer before the backend has used the write.
  s.adapter.do_io_close();
  free_MIOBuffer(s.buffer);
  s.buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_128);
  s.reader = s.buffer->alloc_reader();

  // Only the probe and the adapter still hold the block, so the adapter's hold is what keeps it for the backend.
  CHECK(probe->refcount() == 2);
}

TEST_CASE("QUICStreamVCAdapter lets go of the held block when the next peek offers nothing")
{
  VCAdapterStream s;

  s.buffer->write("0123456789", 10);
  s.adapter.do_io_write(nullptr, 10, s.reader);
  IOBufferBlock *block = s.reader->get_current_block();
  int const      refs  = block->refcount();
  iovec          iov[1];
  size_t         bytes = 0;

  REQUIRE(s.adapter.peek(iov, 1, 10, bytes) == 1);
  REQUIRE(block->refcount() == refs + 1);

  s.reader->size_limit = 0;
  CHECK(s.adapter.peek(iov, 1, 10, bytes) == 0);
  CHECK(block->refcount() == refs);
}

TEST_CASE("QUICStreamVCAdapter sends the FIN of a stream with no data left through writev_stream")
{
  VCAdapterStream         s;
  CapturingGatherStreamIO io;

  s.adapter.do_io_write(nullptr, 0, s.reader);

  CHECK(s.stream.send_data(io, QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT) == 0);
  CHECK(io.writev_calls == 1);
  CHECK(io.fins_accepted == 1);
  CHECK_FALSE(s.stream.has_data_to_send());
}

TEST_CASE("QUICStream::send_data writes on while the backend regains room during the event")
{
  constexpr size_t   room   = 10 * 1024;
  constexpr size_t   budget = 64 * 1024;
  QUICStream         stream(nullptr, 0);
  ChainTestAdapter   adapter(stream, std::vector<size_t>(16, 8 * 1024));
  GatherTestStreamIO io;

  stream.set_io_adapter(&adapter);

  // Every write fills the room it was offered, and the backend frees that much again while taking it, so the stream
  // can go on until the event's budget is used.
  io.write_capacity = room;
  io.refill_to      = room;
  CHECK(stream.send_data(io, budget) == static_cast<int64_t>(budget));
  CHECK(io.total_accepted == budget);
  CHECK(io.fins_accepted == 0);
  CHECK(stream.has_data_to_send());
}

TEST_CASE("QUICStreamVCAdapter::reenable asks for a send while data or the FIN is waiting")
{
  VCAdapterStream s;

  SECTION("data buffered from the reader's position")
  {
    VIO *vio = s.adapter.do_io_write(nullptr, INT64_MAX, s.reader);

    // Nothing is buffered and the length is not known yet, so there is nothing to send.
    s.adapter.reenable(vio);
    CHECK(s.info.updates == 0);

    // The reader starts inside the block, as it does once part of a block was sent.
    s.buffer->write("0123456789", 10);
    s.reader->consume(4);
    s.adapter.reenable(vio);
    CHECK(s.info.updates == 1);

    s.reader->consume(6);
    s.adapter.reenable(vio);
    CHECK(s.info.updates == 1);
  }

  SECTION("the FIN of a write whose length has been reached")
  {
    VIO *vio = s.adapter.do_io_write(nullptr, 0, s.reader);
    s.adapter.reenable(vio);
    CHECK(s.info.updates == 1);
  }

  SECTION("not data past a bounded reader's limit")
  {
    s.buffer->write("0123456789", 10);
    s.reader->size_limit = 0;
    VIO *vio             = s.adapter.do_io_write(nullptr, INT64_MAX, s.reader);
    s.adapter.reenable(vio);
    CHECK(s.info.updates == 0);
  }
}

TEST_CASE("QUICStream::compute_fair_send_budget")
{
  SECTION("No contention (0 or 1 writable streams) returns the max budget")
  {
    CHECK(QUICStream::compute_fair_send_budget(0) == QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT);
    CHECK(QUICStream::compute_fair_send_budget(1) == QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT);
  }

  SECTION("Heavy contention clamps to the min budget")
  {
    CHECK(QUICStream::compute_fair_send_budget(100) == QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT);
  }

  SECTION("Mid-range contention divides the max budget evenly")
  {
    CHECK(QUICStream::compute_fair_send_budget(8) == QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT / 8);
  }

  SECTION("Floor-transition boundary")
  {
    // MAX / MIN is the exact stream count at which the division result equals the floor.
    const size_t boundary = QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT / QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT;

    CHECK(QUICStream::compute_fair_send_budget(boundary) == QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT);
    CHECK(QUICStream::compute_fair_send_budget(boundary + 1) == QUICStream::MIN_STREAM_SEND_BYTES_PER_EVENT);
  }
}

TEST_CASE("QUICStream::next_aggregate_limit keeps a write pass within the connection's per-event budget")
{
  constexpr size_t budget  = QUICStream::MAX_CONNECTION_SEND_BYTES_PER_EVENT;
  constexpr size_t mtu     = 1452;     ///< The largest datagram the connection sends.
  constexpr size_t quantum = 10 * mtu; ///< One aggregate's capacity.

  struct AggregateCase {
    char const *description; ///< What the case exercises.
    size_t      capacity;    ///< What one aggregate can hold.
    size_t      sent;        ///< Bytes the pass has sent so far.
    size_t      expected;    ///< The most the next aggregate may carry.
  };

  auto const test = GENERATE(values<AggregateCase>({
    {"a fresh pass gets a whole aggregate",                quantum, 0,                      quantum      },
    {"less than an aggregate left of the budget",          quantum, budget - 3 * mtu - 100, 3 * mtu + 100},
    {"exactly one datagram left of the budget",            quantum, budget - mtu,           mtu          },
    {"less than one datagram left ends the pass",          quantum, budget - mtu + 1,       0            },
    {"a spent budget ends the pass",                       quantum, budget,                 0            },
    {"a pass past its budget gets nothing",                quantum, budget + 1,             0            },
    {"an aggregate too small for one datagram sends none", mtu - 1, 0,                      0            },
  }));
  CAPTURE(test.description, test.capacity, test.sent);

  CHECK(QUICStream::next_aggregate_limit(test.capacity, mtu, test.sent) == test.expected);
}
