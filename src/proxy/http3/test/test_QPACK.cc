/** @file
 *
 *  A brief file description
 *
 *  @section license License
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

#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>
#include "proxy/hdrs/XPACK.h"
#include "proxy/http3/QPACK.h"
#include "proxy/hdrs/HTTP.h"
#include "iocore/net/quic/Mock.h"

// Declared in main_qpack.cc
extern char qifdir[256];
extern char encdir[256];
extern char decdir[256];
extern int  tablesize;
extern int  streams;
extern int  ackmode;
extern char appname[256];
extern char pattern[256];

constexpr int ACK_MODE_IMMEDIATE = 1;
// constexpr int ACK_MODE_NONE      = 0;

constexpr int      MAX_SEQUENCE   = 1024;
constexpr uint64_t MAX_FIELD_SIZE = 32768;

class TestQUICConnection : public MockQUICConnection
{
};

class QUICApplicationDriver
{
public:
  QUICApplicationDriver() {}

  QUICConnection *
  get_connection()
  {
    return &this->_connection;
  }

private:
  TestQUICConnection _connection;
};

// TODO: QUICUnidirectionalStream should be used if there
class TestQUICStream : public QUICStream
{
public:
  TestQUICStream(QUICStreamId sid) : TestQUICStream(std::make_unique<MockQUICConnectionInfoProvider>(), sid) {}

  void
  write(const uint8_t *buf, size_t buf_len, QUICOffset offset, bool last)
  {
    this->_adapter->write(offset, buf, buf_len, last);
    this->_adapter->encourge_read();
  }

  size_t
  read(uint8_t *buf, size_t buf_len)
  {
    this->_adapter->encourge_read();
    auto           ibb = this->_adapter->read(buf_len);
    IOBufferReader reader;
    reader.block = ibb;
    auto nread   = reader.read(buf, buf_len);
    this->_adapter->consume(nread);
    return nread;
  }

private:
  TestQUICStream(std::unique_ptr<MockQUICConnectionInfoProvider> info, QUICStreamId sid)
    : QUICStream(info.get(), sid), _info(std::move(info))
  {
  }

  std::unique_ptr<MockQUICConnectionInfoProvider> _info;
};

class TestQPACKEventHandler : public Continuation
{
public:
  TestQPACKEventHandler() : Continuation() { SET_HANDLER(&TestQPACKEventHandler::event_handler); }

  int
  event_handler(int event, Event * /* data ATS_UNUSED */)
  {
    this->_event = event;
    ++this->_events_seen;
    return 0;
  }

  int
  last_event() const
  {
    return this->_event.load();
  }

  // Delivered on an event thread, so wait for this to move rather than sleeping
  // a fixed time when the handler must outlive the events QPACK schedules.
  int
  events_seen() const
  {
    return this->_events_seen.load();
  }

  bool
  wait_for_events(int expected)
  {
    for (int i = 0; i < 5000 && this->_events_seen.load() < expected; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return this->_events_seen.load() >= expected;
  }

private:
  std::atomic<int> _event{0};
  std::atomic<int> _events_seen{0};
};

/** A QPACK decoder and the encoder stream feeding it.
 *
 * Held through a shared_ptr so that a queued event that has not run yet keeps
 * what it references alive, even if the test has already stopped waiting for
 * it.
 */
struct TestQPACKFixture {
  QUICApplicationDriver driver;
  QPACK                 qpack{driver.get_connection(), UINT32_MAX, 1024, 1, MAX_FIELD_SIZE};
  TestQUICStream        encoder_stream{0};
  TestQPACKEventHandler event_handler;
  HTTPHdr               hdr;

  std::atomic<bool> done{false};
  std::atomic<int>  decode_result{0};

  TestQPACKFixture() { hdr.create(HTTPType::REQUEST); }
  ~TestQPACKFixture() { hdr.destroy(); }
};

/** Feed an encoder stream instruction to QPACK, then decode a header block.
 *
 * Everything runs on one event thread. QUICStreamVCAdapter schedules its read
 * ready event on this_ethread(), so opening the stream from the thread running
 * the test would queue that event where no event loop runs and the write would
 * go unnoticed. Decoding from the test's thread would then reach the same QPACK
 * object the encoder stream read is running on, without QPACK's continuation
 * mutex held, so the decode is driven from here as well.
 *
 * The write schedules the read ready event before this handler returns, and
 * rescheduling from inside the handler therefore lands behind it. The second
 * call runs with the encoder stream instruction already processed.
 */
class TestQPACKEncoderStreamDriver : public Continuation
{
public:
  TestQPACKEncoderStreamDriver(std::shared_ptr<TestQPACKFixture> fixture, const uint8_t *instruction, size_t instruction_len,
                               const uint8_t *header_block, size_t header_block_len)
    : Continuation(new_ProxyMutex()),
      _fixture(std::move(fixture)),
      _instruction(instruction),
      _instruction_len(instruction_len),
      _header_block(header_block),
      _header_block_len(header_block_len)
  {
    SET_HANDLER(&TestQPACKEncoderStreamDriver::drive);
  }

  int
  drive(int /* event ATS_UNUSED */, Event * /* data ATS_UNUSED */)
  {
    if (!this->_instruction_written) {
      this->_instruction_written = true;
      this->_fixture->qpack.on_stream_open(this->_fixture->encoder_stream);
      this->_fixture->encoder_stream.write(this->_instruction, this->_instruction_len, 0, false);
      this_ethread()->schedule_imm(this);
      return 0;
    }

    this->_fixture->decode_result = this->_fixture->qpack.decode(1, this->_header_block, this->_header_block_len,
                                                                 this->_fixture->hdr, &this->_fixture->event_handler);
    this->_fixture->done          = true;

    // Nothing else is scheduled for this continuation, so it can retire here
    // rather than outliving the test on the stack.
    delete this;
    return 0;
  }

private:
  std::shared_ptr<TestQPACKFixture> _fixture;
  const uint8_t                    *_instruction;
  size_t                            _instruction_len;
  const uint8_t                    *_header_block;
  size_t                            _header_block_len;
  bool                              _instruction_written = false;
};

/** Wait for @a flag to be set.
 *
 * @param[in] flag The flag an event thread sets when it is done.
 * @param[in] timeout The longest time to wait for @a flag.
 *
 * @return true if @a flag was set, false on timeout.
 */
static bool
wait_for(const std::atomic<bool> &flag, std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
  constexpr auto interval = std::chrono::milliseconds(10);

  for (auto waited = std::chrono::milliseconds(0); waited < timeout; waited += interval) {
    if (flag) {
      return true;
    }
    std::this_thread::sleep_for(interval);
  }
  return flag;
}

/** Run @a call on an event thread and wait for it to return.
 *
 * QPACK delivers a decode's result on the thread the decode started on, and
 * keeps the results it has not delivered on a list only that thread touches,
 * so a test has to start its decodes, and cancel them, there.
 */
static int
run_on_event_thread(std::function<int()> call)
{
  struct Result {
    std::atomic<int>  value{0};
    std::atomic<bool> done{false};
  };

  class Call : public Continuation
  {
  public:
    Call(std::function<int()> call, std::shared_ptr<Result> result)
      : Continuation(new_ProxyMutex()), _call(std::move(call)), _result(std::move(result))
    {
      SET_HANDLER(&Call::run);
    }

    int
    run(int /* event ATS_UNUSED */, Event * /* data ATS_UNUSED */)
    {
      this->_result->value = this->_call();
      this->_result->done  = true;
      delete this;
      return 0;
    }

  private:
    std::function<int()>    _call;
    std::shared_ptr<Result> _result;
  };

  auto result = std::make_shared<Result>();

  eventProcessor.all_ethreads[0]->schedule_imm(new Call(std::move(call), result));
  if (!wait_for(result->done)) {
    // The queued call still refers to the caller's locals, so unwinding past
    // them would let it run on freed stack. A stuck event thread spoils every
    // later test anyway.
    std::fprintf(stderr, "event thread stalled\n");
    std::abort();
  }
  return result->value;
}

static int
decode_on_event_thread(QPACK &qpack, uint64_t stream_id, const uint8_t *header_block, size_t header_block_len, HTTPHdr &hdr,
                       Continuation *cont)
{
  return run_on_event_thread([&] { return qpack.decode(stream_id, header_block, header_block_len, hdr, cont); });
}

/** Wait for @a event_handler to observe @a expected_event.
 *
 * QPACK reports decode results by scheduling an event on an event thread, so a
 * test has to wait for that callback. Polling keeps the common case fast while
 * still failing, rather than hanging, when the event never arrives.
 *
 * @param[in] event_handler The handler that receives the QPACK events.
 * @param[in] expected_event The event to wait for.
 * @param[in] timeout The longest time to wait for @a expected_event.
 *
 * @return true if @a expected_event was observed, false on timeout.
 */
static bool
wait_for_event(const TestQPACKEventHandler &event_handler, int expected_event,
               std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
  constexpr auto interval = std::chrono::milliseconds(10);

  for (auto waited = std::chrono::milliseconds(0); waited < timeout; waited += interval) {
    if (event_handler.last_event() == expected_event) {
      return true;
    }
    std::this_thread::sleep_for(interval);
  }
  return event_handler.last_event() == expected_event;
}

static int
load_qif_file(const char *filename, HTTPHdr **headers)
{
  HTTPHdr      *hdr = nullptr;
  int           n   = 0;
  std::ifstream ifs(filename);
  std::string   line;

  while (std::getline(ifs, line)) {
    if (line.empty()) {
      if (hdr) {
        headers[n++] = hdr;
        hdr          = nullptr;
      } else {
        continue;
      }
    } else if (line.at(0) == '#') {
      continue;
    } else {
      if (!hdr) {
        hdr = new HTTPHdr();
        hdr->create(HTTPType::REQUEST);
      }
      auto tab   = line.find_first_of('\t');
      auto name  = line.substr(0, tab);
      auto value = line.substr(tab + 1);
      auto field = hdr->field_create(std::string_view{name.c_str(), tab});
      hdr->field_attach(field);
      hdr->field_value_set(field, std::string_view{value.c_str(), line.length() - tab - 1});
    }
  }
  if (hdr) {
    headers[n++] = hdr;
  }

  return n;
}

void
output_encoder_stream_data(FILE *fd, TestQUICStream *stream)
{
  uint8_t buf[1024];

  // Write StreamId (0)
  uint64_t stream_id = 0;
  fwrite(reinterpret_cast<uint8_t *>(&stream_id), 8, 1, fd);

  // Skip 32 bits for Length
  fseek(fd, 4, SEEK_CUR);

  // Write QPACKData
  uint64_t total, nread;
  total = 0;
  while ((nread = stream->read(buf, sizeof(buf))) > 0) {
    fwrite(buf, nread, 1, fd);
    total += nread;
  }

  // Back to the position for Length
  fseek(fd, -(total + 4), SEEK_CUR);

  // Write Length
  uint32_t len = htobe32(total);
  fwrite(reinterpret_cast<uint8_t *>(&len), 4, 1, fd);

  // Back to the tail
  fseek(fd, 0, SEEK_END);
}

void
output_encoded_data(FILE *fd, uint64_t stream_id, IOBufferReader *header_block_reader)
{
  uint8_t buf[1024];

  // Write StreamId
  stream_id = htobe64(stream_id);
  fwrite(reinterpret_cast<uint8_t *>(&stream_id), 8, 1, fd);

  // Skip 32 bits for Length
  fseek(fd, 4, SEEK_CUR);

  // Write QPACKData
  int64_t total, nread;
  total = 0;
  while ((nread = header_block_reader->read(buf, sizeof(buf))) > 0) {
    fwrite(buf, nread, 1, fd);
    total += nread;
  }

  // Back to the position for Length
  fseek(fd, -(total + 4), SEEK_CUR);

  // Write Length
  uint32_t len = htobe32(total);
  fwrite(reinterpret_cast<uint8_t *>(&len), 4, 1, fd);

  // Back to the tail
  fseek(fd, 0, SEEK_END);
}

void
output_decoded_headers(FILE *fd, std::vector<std::unique_ptr<HTTPHdr>> &headers, uint64_t n)
{
  for (uint64_t i = 0; i < n; ++i) {
    HTTPHdr *header_set = headers[i].get();
    if (!header_set) {
      continue;
    }
    fprintf(fd, "# stream %" PRIu64 "\n", i + 1);
    MIMEFieldIter field_iter;
    for (auto const &field : *header_set) {
      Arena arena;
      auto  name{field.name_get()};
      char *lowered_name = arena.str_store(name.data(), name.length());
      for (size_t i = 0; i < name.length(); i++) {
        lowered_name[i] = ParseRules::ink_tolower(lowered_name[i]);
      }
      auto value{field.value_get()};
      fprintf(fd, "%.*s\t%.*s\n", static_cast<int>(name.length()), lowered_name, static_cast<int>(value.length()), value.data());
    }
    fprintf(fd, "\n");
  }
}

static int
read_block(FILE *fd, uint64_t &stream_id, uint8_t **head, uint32_t &block_len)
{
  size_t len;

  // Read Stream ID
  len = fread(&stream_id, 1, 8, fd);
  if (len != 8) {
    return -1;
  }
  stream_id = be64toh(stream_id);

  // Read Length
  len = fread(&block_len, 1, 4, fd);
  if (len != 4) {
    return -1;
  }
  block_len = be32toh(block_len);

  // Set the head of block
  *head = reinterpret_cast<uint8_t *>(ats_malloc(block_len));
  len   = fread(*head, 1, block_len, fd);
  if (len != block_len) {
    ats_free(*head);
    return -1;
  }

  return 0;
}

void
acknowledge_header_block(TestQUICStream *stream, uint64_t stream_id)
{
  uint8_t buf[128];

  buf[0]  = 0x80;
  int ret = xpack_encode_integer(buf, buf + sizeof(buf), stream_id, 7);
  stream->write(buf, ret, 0, stream_id);
}

static int
test_encode(const char *qif_file, const char *out_file, int dts, int mbs, int am)
{
  int ret = 0;

  FILE *fd = fopen(out_file, "w");
  if (!fd) {
    std::cerr << "couldn't open file: " << out_file << std::endl;
    REQUIRE(false);
    return -1;
  }

  HTTPHdr *requests[MAX_SEQUENCE] = {nullptr};
  int      n_requests             = load_qif_file(qif_file, requests);

  QUICApplicationDriver driver;
  QPACK                *qpack          = new QPACK(driver.get_connection(), UINT32_MAX, dts, mbs, MAX_FIELD_SIZE);
  TestQUICStream       *encoder_stream = new TestQUICStream(0);
  TestQUICStream       *decoder_stream = new TestQUICStream(10);
  qpack->on_stream_open(*encoder_stream);
  qpack->on_stream_open(*decoder_stream);
  qpack->set_encoder_stream(encoder_stream->id());
  qpack->set_decoder_stream(decoder_stream->id());

  uint64_t        stream_id           = 1;
  MIOBuffer      *header_block        = new_MIOBuffer(BUFFER_SIZE_INDEX_32K);
  uint64_t        header_block_len    = 0;
  IOBufferReader *header_block_reader = header_block->alloc_reader();
  for (int i = 0; i < n_requests; ++i) {
    HTTPHdr *hdr = requests[i];
    ret          = qpack->encode(stream_id, *hdr, header_block, header_block_len);
    if (ret < 0) {
      break;
    }

    output_encoder_stream_data(fd, encoder_stream);
    output_encoded_data(fd, stream_id, header_block_reader);

    if (am == ACK_MODE_IMMEDIATE) {
      acknowledge_header_block(decoder_stream, stream_id);
    }

    ++stream_id;
  }

  fflush(fd);
  fclose(fd);

  return ret;
}

static int
test_decode(const char *enc_file, const char *out_file, int dts, int mbs)
{
  int ret = 0;

  FILE *fd_in = fopen(enc_file, "r");
  if (!fd_in) {
    std::cerr << "couldn't open file: " << enc_file << std::endl;
    REQUIRE(false);
    return -1;
  }

  FILE *fd_out = fopen(out_file, "w");
  if (!fd_out) {
    std::cerr << "couldn't open file: " << out_file << std::endl;
    fclose(fd_in);
    REQUIRE(false);
    return -1;
  }

  // HTTPHdr *requests[MAX_SEQUENCE];
  // int n_requests = load_qif_file(qif_file, requests);

  TestQPACKEventHandler *event_handler = new TestQPACKEventHandler();

  QUICApplicationDriver driver;
  QPACK                *qpack          = new QPACK(driver.get_connection(), UINT32_MAX, dts, mbs, MAX_FIELD_SIZE);
  TestQUICStream       *encoder_stream = new TestQUICStream(0);
  qpack->on_stream_open(*encoder_stream);

  int      offset = 0;
  uint8_t *block  = nullptr;
  uint32_t block_len;
  int      read_len = 0;

  uint64_t                              stream_id = 1;
  std::vector<std::unique_ptr<HTTPHdr>> header_sets(MAX_SEQUENCE);
  int                                   n_headers = 0;
  while ((read_len = read_block(fd_in, stream_id, &block, block_len)) >= 0) {
    if (stream_id == encoder_stream->id()) {
      encoder_stream->write(block, block_len, offset, false);
      offset += block_len;
    } else {
      if (!header_sets[stream_id - 1]) {
        header_sets[stream_id - 1] = std::make_unique<HTTPHdr>();
        header_sets[stream_id - 1]->create(HTTPType::REQUEST);
        ++n_headers;
      }
      decode_on_event_thread(*qpack, stream_id, block, block_len, *header_sets[stream_id - 1], event_handler);
    }
    ats_free(block);
  }

  if (!feof(fd_in)) {
    REQUIRE(false);
    return -1;
  }

  sleep(1);

  CHECK(event_handler->last_event() == QPACK_EVENT_DECODE_COMPLETE);

  output_decoded_headers(fd_out, header_sets, n_headers);

  for (unsigned int i = 0; i < header_sets.size(); ++i) {
    if (header_sets[i]) {
      header_sets[i]->destroy();
    }
  }
  fflush(fd_in);
  fclose(fd_in);
  fflush(fd_out);
  fclose(fd_out);
  return ret;
}

TEST_CASE("Decoding out-of-range static table indexes fails", "[qpack-decode]")
{
  QUICApplicationDriver driver;
  QPACK                 qpack(driver.get_connection(), UINT32_MAX, 0, 0, MAX_FIELD_SIZE);
  TestQPACKEventHandler event_handler;
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  const uint8_t header_block[] = {
    0x00, // Required Insert Count.
    0x00, // Delta Base.
    0xff, // Indexed static field with an extended 6-bit index.
    0x24, // Index 99, one past the end of the 99-entry static table.
  };

  CHECK(decode_on_event_thread(qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 0);

  CHECK(wait_for_event(event_handler, QPACK_EVENT_DECODE_FAILED));

  hdr.destroy();
}

TEST_CASE("The field section size limit counts 32 octets per field", "[qpack-decode]")
{
  // Static index 5 is "cookie" with an empty value: 6 octets of name and value, 38 with the per-field overhead. The limit
  // is exactly the size of fields_within_limit cookies, so the passing case sits on it.
  constexpr size_t   fields_within_limit    = 107;
  constexpr uint32_t max_field_section_size = 38 * fields_within_limit;

  auto decode_cookies = [](size_t count) {
    QUICApplicationDriver driver;
    QPACK                 qpack(driver.get_connection(), max_field_section_size, 0, 0, MAX_FIELD_SIZE);
    TestQPACKEventHandler event_handler;
    HTTPHdr               hdr;

    // Required Insert Count 0, Delta Base 0, then one indexed static field line per cookie.
    std::vector<uint8_t> header_block{0x00, 0x00};
    header_block.insert(header_block.end(), count, 0xc5);

    hdr.create(HTTPType::REQUEST);
    CHECK(decode_on_event_thread(qpack, 1, header_block.data(), header_block.size(), hdr, &event_handler) == 0);
    CHECK(event_handler.wait_for_events(1));
    int const event = event_handler.last_event();
    hdr.destroy();

    return event;
  };

  CHECK(decode_cookies(fields_within_limit) == QPACK_EVENT_DECODE_COMPLETE);
  CHECK(decode_cookies(fields_within_limit + 1) == QPACK_EVENT_DECODE_FIELD_SECTION_TOO_LARGE);
}

TEST_CASE("An out-of-range encoder stream name reference invalidates the decoder", "[qpack-decode]")
{
  static const uint8_t insert_with_name_ref[] = {
    0xff, // Insert With Name Reference, static, with an extended 6-bit index.
    0x24, // Index 99, one past the end of the 99-entry static table.
    0x01, // A one byte, unencoded value follows.
    'x',
  };
  static const uint8_t empty_header_block[] = {
    0x00, // Required Insert Count.
    0x00, // Delta Base.
  };

  auto fixture = std::make_shared<TestQPACKFixture>();

  eventProcessor.all_ethreads[0]->schedule_imm(new TestQPACKEncoderStreamDriver(
    fixture, insert_with_name_ref, sizeof(insert_with_name_ref), empty_header_block, sizeof(empty_header_block)));

  REQUIRE(wait_for(fixture->done));

  // The rejected insert has to leave the decoder invalid rather than insert an
  // entry built from an out-of-range lookup.
  CHECK(fixture->decode_result == -1);
  CHECK(wait_for_event(fixture->event_handler, QPACK_EVENT_DECODE_FAILED));
}

TEST_CASE("Encoding", "[qpack-encode]")
{
  struct dirent *d;
  DIR           *dir = opendir(qifdir);

  if (dir == nullptr) {
    std::cerr << "couldn't open dir: " << qifdir << std::endl;
    return;
  }

  struct stat st;
  char        qif_file[PATH_MAX + 1] = "";
  char        out_file[PATH_MAX + 1] = "";
  strcat(qif_file, qifdir);
  strcat(out_file, encdir);

  while ((d = readdir(dir)) != nullptr) {
    char section_name[1024];
    snprintf(section_name, sizeof(section_name), "%s: DTS=%d, MBS=%d, AM=%d", d->d_name, tablesize, streams, ackmode);
    SECTION(section_name)
    {
      qif_file[strlen(qifdir)]     = '/';
      qif_file[strlen(qifdir) + 1] = '\0';
      ink_strlcat(qif_file, d->d_name, sizeof(qif_file));
      stat(qif_file, &st);
      if (S_ISREG(st.st_mode) && strstr(d->d_name, ".qif") == (d->d_name + (strlen(d->d_name) - 4))) {
        snprintf(out_file + strlen(encdir), sizeof(out_file) - strlen(encdir), "/ats/%s.ats.%d.%d.%d", d->d_name, tablesize,
                 streams, ackmode);
        CHECK(test_encode(qif_file, out_file, tablesize, streams, ackmode) == 0);
      }
    }
  }
}

// QPACK::decode() parses the Required Insert Count varint from the header
// block prefix and stores the decoded value in a uint16_t local; the call site
// must reject a varint whose value exceeds the uint16_t range, otherwise the
// value silently truncates and the decoder proceeds with corrupted state.
// Drive QPACK::decode() with a 4-byte 8-bit-prefix varint encoding 0x10000
// and assert that the decoder reports failure rather than accepting it.
TEST_CASE("decode() rejects oversized Required Insert Count at entry", "[qpack-decode-entry-bounds]")
{
  QUICApplicationDriver driver;
  auto                  qpack   = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 4096, 100, MAX_FIELD_SIZE);
  auto                  handler = std::make_unique<TestQPACKEventHandler>();

  HTTPHdr hdr;
  hdr.create(HTTPType::REQUEST);

  uint8_t  block[16] = {0};
  uint8_t *p         = block;
  int      enc_len   = xpack_encode_integer(p, p + sizeof(block), 0x10000, 8);
  REQUIRE(enc_len > 0);
  p                += enc_len;
  *p++              = 0x00;
  size_t block_len  = static_cast<size_t>(p - block);

  int sync_ret = decode_on_event_thread(*qpack, 1, block, block_len, hdr, handler.get());

  // decode() schedules its result asynchronously when it returns >= 0; only
  // wait in that case. A synchronous failure (sync_ret < 0) means no event
  // will be delivered and there is nothing to wait for.
  if (sync_ret >= 0) {
    sleep(1);
  }

  CAPTURE(sync_ret);
  CAPTURE(handler->last_event());
  CHECK_FALSE((sync_ret == 0 && handler->last_event() == QPACK_EVENT_DECODE_COMPLETE));
  CHECK((sync_ret < 0 || handler->last_event() == QPACK_EVENT_DECODE_FAILED));

  hdr.destroy();
}

// QPACK::encode() compresses a header set into IOBufferBlocks that are then
// framed as a HEADERS frame. A response whose compressed fields do not fit in a
// single 2 KB block must still be encoded in full; a field that is silently
// dropped never reaches the client. Encode a large header set, decode the
// resulting header block with a second QPACK instance and check that every
// field survived the round trip.
TEST_CASE("encode() keeps every field of a header set larger than one buffer block", "[qpack-encode-large]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 0, 0, MAX_FIELD_SIZE);
  auto                  decoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 0, 0, MAX_FIELD_SIZE);
  auto                  handler = std::make_unique<TestQPACKEventHandler>();

  constexpr int    NUM_FIELDS             = 64;
  constexpr size_t VALUE_LENGTH           = 256;
  constexpr size_t OVERSIZED_VALUE_LENGTH = 1024;

  HTTPHdr original;
  original.create(HTTPType::RESPONSE);

  // The encoded size bound of this field exceeds the initial 2 KB block, so encode() has to replace that block before
  // anything is written to it.
  std::string oversized_value(OVERSIZED_VALUE_LENGTH, 'z');
  MIMEField  *oversized = original.field_create(std::string_view{"x-oversized-header"});
  original.field_attach(oversized);
  original.field_value_set(oversized, oversized_value);

  for (int i = 0; i < NUM_FIELDS; ++i) {
    char name[32];
    snprintf(name, sizeof(name), "x-large-header-%02d", i);
    std::string value(VALUE_LENGTH, static_cast<char>('a' + (i % 26)));
    MIMEField  *field = original.field_create(std::string_view{name});
    original.field_attach(field);
    original.field_value_set(field, value);
  }

  MIOBuffer      *header_block        = new_MIOBuffer(BUFFER_SIZE_INDEX_32K);
  IOBufferReader *header_block_reader = header_block->alloc_reader();
  uint64_t        header_block_len    = 0;

  REQUIRE(encoder->encode(1, original, header_block, header_block_len) == 0);
  REQUIRE(header_block_len == static_cast<uint64_t>(header_block_reader->read_avail()));

  std::vector<uint8_t> block(header_block_len);
  header_block_reader->memcpy(block.data(), block.size());

  HTTPHdr decoded;
  decoded.create(HTTPType::RESPONSE);
  REQUIRE(decode_on_event_thread(*decoder, 1, block.data(), block.size(), decoded, handler.get()) == 0);
  sleep(1);
  REQUIRE(handler->last_event() == QPACK_EVENT_DECODE_COMPLETE);

  CHECK(decoded.fields_count() == original.fields_count());
  for (auto &field : original) {
    auto name = field.name_get();
    CAPTURE(name);
    MIMEField *decoded_field = decoded.field_find(name);
    REQUIRE(decoded_field != nullptr);
    CHECK(decoded_field->value_get() == field.value_get());
  }

  decoded.destroy();
  original.destroy();
  header_block->dealloc_reader(header_block_reader);
  free_MIOBuffer(header_block);
}

TEST_CASE("Decoding", "[qpack-decode]")
{
  char app_dir[PATH_MAX + 1] = "";
  snprintf(app_dir, sizeof(app_dir), "%s/%s", encdir, appname);
  struct dirent *d;
  DIR           *dir = opendir(app_dir);

  if (dir == nullptr) {
    std::cerr << "couldn't open dir: " << app_dir << std::endl;
    return;
  }

  struct stat st;
  char        enc_file[PATH_MAX + 1] = "";
  char        out_file[PATH_MAX + 1] = "";
  strcat(enc_file, encdir);
  strcat(out_file, decdir);

  while ((d = readdir(dir)) != nullptr) {
    char section_name[1024];
    snprintf(section_name, sizeof(section_name), "%s: DTS=%d, MBS=%d, AM=%d, APP=%s", d->d_name, tablesize, streams, ackmode,
             appname);
    SECTION(section_name)
    {
      snprintf(enc_file + strlen(encdir), sizeof(enc_file) - strlen(encdir), "/%s/%s", appname, d->d_name);
      stat(enc_file, &st);
      if (S_ISREG(st.st_mode) && strstr(d->d_name, pattern)) {
        snprintf(out_file + strlen(decdir), sizeof(out_file) - strlen(decdir), "/%s/%s.decoded", appname, d->d_name);
        CHECK(test_decode(enc_file, out_file, tablesize, streams) == 0);
      }
    }
  }
}

// QPACK::_arena and the encoder stream handler are private. This reaches them so
// a test can tell whether the arena got back everything QPACK allocated out of it.
struct QPACKTestAccess {
  // Arena::free() never inspects the last block on its list, so nothing rewinds
  // while the arena holds a single block. Allocate until a release is seen to
  // rewind, which happens once a second block heads the list. That block is
  // mostly free; the allocations under test must fit in it, otherwise they open
  // a new head block and the water level moves for that reason.
  static void
  skip_first_block(QPACK &qpack)
  {
    for (int i = 0; i < 1000; ++i) {
      char *probe = qpack._arena.str_alloc(1);

      qpack._arena.str_free(probe);
      if (water_level(qpack) == probe) {
        return;
      }
      qpack._arena.str_alloc(64);
    }
    FAIL("the arena never rewound a release");
  }

  // Arena has no water level accessor. The address the next allocation gets
  // stands in for it.
  static void *
  water_level(QPACK &qpack)
  {
    char *probe = qpack._arena.str_alloc(1);

    qpack._arena.str_free(probe);
    return probe;
  }

  // Hands encoder stream instructions straight to the handler a read on the
  // encoder stream ends up in, on the calling thread. That skips event dispatch,
  // the stream id routing in _on_read_ready() and QPACK's mutex, none of which
  // touch the arena. Nothing else runs QPACK while a test calls this.
  static void
  read_encoder_stream(QPACK &qpack, const uint8_t *instructions, size_t len)
  {
    MIOBuffer      *buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
    IOBufferReader *reader = buffer->alloc_reader();

    buffer->write(instructions, len);
    qpack._on_encoder_stream_read_ready(*reader);
    free_MIOBuffer(buffer);
  }

  static void
  read_decoder_stream(QPACK &qpack, const uint8_t *instructions, size_t len)
  {
    MIOBuffer      *buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
    IOBufferReader *reader = buffer->alloc_reader();

    buffer->write(instructions, len);
    qpack._on_decoder_stream_read_ready(*reader);
    free_MIOBuffer(buffer);
  }

  static void
  set_dynamic_table_capacity(QPACK &qpack, uint32_t capacity)
  {
    qpack._dynamic_table.update_maximum_size(capacity);
  }

  static uint32_t
  entries_inserted(const QPACK &qpack)
  {
    return qpack._dynamic_table.entries_inserted();
  }

  static uint16_t
  largest_known_received_index(const QPACK &qpack)
  {
    return qpack._largest_known_received_index;
  }

  // The instructions QPACK has queued for its decoder stream that the stream has not taken yet.
  static std::vector<uint8_t>
  queued_decoder_stream_instructions(QPACK &qpack)
  {
    return queued(*qpack._decoder_stream_sending_instructions_reader);
  }

  // The instructions QPACK has queued for its encoder stream that the stream has not taken yet.
  static std::vector<uint8_t>
  queued_encoder_stream_instructions(QPACK &qpack)
  {
    return queued(*qpack._encoder_stream_sending_instructions_reader);
  }

private:
  static std::vector<uint8_t>
  queued(IOBufferReader &reader)
  {
    std::vector<uint8_t> bytes(reader.read_avail());

    reader.memcpy(bytes.data(), bytes.size());
    return bytes;
  }
};

// Decodes one Literal Header Field Without Name Reference. That is the field
// representation whose name and value are both allocated out of QPACK's
// per-connection arena and released again once the header is attached, so it is
// the path that cares about the order those releases happen in.
TEST_CASE("Decoding a literal header field without name reference", "[qpack-literal-decode]")
{
  QUICApplicationDriver driver;
  // decode() schedules its completion event on an event thread and hands it
  // this handler, so every decode below is waited on before anything it can
  // reach goes out of scope.
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 0, 0, MAX_FIELD_SIZE);

  // Header Data Prefix: Required Insert Count 0, Delta Base 0.
  // Then 0x23: 001 N H <Name Length (3+)>, no never-index, no huffman, name of
  // 3 bytes. Then 0x03: H <Value Length (7+)>, no huffman, value of 3 bytes.
  // clang-format off
  const uint8_t header_block[] = {
    0x00, 0x00,
    0x23, 'a', 'b', 'c',
    0x03, 'x', 'y', 'z',
  };
  // clang-format on

  SECTION("the name and value survive the decode")
  {
    HTTPHdr hdr;
    hdr.create(HTTPType::REQUEST);

    REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 0);
    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);

    MIMEField *field = hdr.field_find("abc");

    REQUIRE(field != nullptr);

    auto value = field->value_get();

    CHECK(value.length() == 3);
    CHECK(memcmp(value.data(), "xyz", 3) == 0);

    hdr.destroy();
  }

  SECTION("the arena gets back what the decode allocated")
  {
    QPACKTestAccess::skip_first_block(*qpack);
    void *water_level = QPACKTestAccess::water_level(*qpack);

    HTTPHdr hdr;
    hdr.create(HTTPType::REQUEST);

    REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 0);
    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(QPACKTestAccess::water_level(*qpack) == water_level);

    hdr.destroy();
  }

  SECTION("the arena gets back the name when the value fails to decode")
  {
    // The value carries the huffman flag and a length of 8, and an all-ones
    // payload is not a decodable huffman sequence.
    // clang-format off
    const uint8_t bad_value_block[] = {
      0x00, 0x00,
      0x23, 'a', 'b', 'c',
      0x88, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    // clang-format on

    QPACKTestAccess::skip_first_block(*qpack);
    void *water_level = QPACKTestAccess::water_level(*qpack);

    HTTPHdr hdr;
    hdr.create(HTTPType::REQUEST);

    REQUIRE(decode_on_event_thread(*qpack, 1, bad_value_block, sizeof(bad_value_block), hdr, &event_handler) == 0);
    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_FAILED);
    CHECK(QPACKTestAccess::water_level(*qpack) == water_level);

    hdr.destroy();
  }

  SECTION("repeated decodes keep returning the same field")
  {
    for (int i = 0; i < 200; i++) {
      HTTPHdr hdr;
      hdr.create(HTTPType::REQUEST);

      REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 0);
      REQUIRE(event_handler.wait_for_events(i + 1));

      MIMEField *field = hdr.field_find("abc");

      REQUIRE(field != nullptr);

      auto value = field->value_get();

      REQUIRE(value.length() == 3);
      REQUIRE(memcmp(value.data(), "xyz", 3) == 0);

      hdr.destroy();
    }
  }
}

// Appends an Insert Without Name Reference: 01 H <Name Length (5+)> <Name> H <Value Length (7+)> <Value>,
// neither string huffman coded. The lengths are written as single prefix bytes, which holds for names
// shorter than 31 bytes and values shorter than 127.
static void
append_insert_without_name_ref(std::vector<uint8_t> &instructions, std::string_view name, std::string_view value)
{
  REQUIRE(name.size() < 31);
  REQUIRE(value.size() < 127);

  instructions.push_back(static_cast<uint8_t>(0x40 | name.size()));
  instructions.insert(instructions.end(), name.begin(), name.end());
  instructions.push_back(static_cast<uint8_t>(value.size()));
  instructions.insert(instructions.end(), value.begin(), value.end());
}

// Appends a Set Dynamic Table Capacity: 001 <Capacity (5+)>. The table starts at capacity 0 (RFC 9204 Section 3.2.3), so an
// encoder stream has to send this before its first insert.
static void
append_set_dynamic_table_capacity(std::vector<uint8_t> &instructions, uint64_t capacity)
{
  uint8_t buf[16];

  buf[0]   = 0x20;
  auto len = xpack_encode_integer(buf, buf + sizeof(buf), capacity, 5);

  REQUIRE(len > 0);
  instructions.insert(instructions.end(), buf, buf + len);
}

// Insert Without Name Reference on the encoder stream allocates the name and the
// value out of QPACK's per-connection arena, and has to give both back once the
// entry is in the dynamic table, or when the value fails to decode.
TEST_CASE("Insert Without Name Reference on the encoder stream", "[qpack-encoder-stream]")
{
  constexpr int      INSERTS  = 200;
  constexpr uint16_t CAPACITY = 16384;

  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  // Room in the dynamic table for every insert below.
  auto qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, CAPACITY, 0, MAX_FIELD_SIZE);

  QPACKTestAccess::skip_first_block(*qpack);
  void *water_level = QPACKTestAccess::water_level(*qpack);

  // Distinct names and values so a decoded field tells which insert it came from.
  std::vector<uint8_t> instructions;

  append_set_dynamic_table_capacity(instructions, CAPACITY);
  for (int i = 0; i < INSERTS; ++i) {
    char name[8];
    char value[8];

    snprintf(name, sizeof(name), "n%03d", i);
    snprintf(value, sizeof(value), "v%03d", i);
    append_insert_without_name_ref(instructions, name, value);
  }

  QPACKTestAccess::read_encoder_stream(*qpack, instructions.data(), instructions.size());
  CHECK(QPACKTestAccess::water_level(*qpack) == water_level);

  // Required Insert Count INSERTS, encoded modulo twice the table's maximum
  // entries (RFC 9204 Section 4.5.1.1), then Delta Base 0 for a Base of INSERTS,
  // then two Indexed Field Lines on the dynamic table: relative index 0 is the
  // last insert and relative index INSERTS - 1 is the first.
  constexpr uint64_t MAX_ENTRIES      = CAPACITY / 32;
  uint8_t            header_block[16] = {0};
  uint8_t           *p                = header_block;
  uint8_t           *end              = header_block + sizeof(header_block);

  p    += xpack_encode_integer(p, end, INSERTS % (2 * MAX_ENTRIES) + 1, 8);
  *p++  = 0x00;
  *p    = 0x80;
  p    += xpack_encode_integer(p, end, 0, 6);
  *p    = 0x80;
  p    += xpack_encode_integer(p, end, INSERTS - 1, 6);

  size_t header_block_len = p - header_block;

  SECTION("every insert lands in the dynamic table")
  {
    HTTPHdr hdr;
    hdr.create(HTTPType::REQUEST);

    // Wait before checking the result: if an insert had failed, decode() would
    // return -1 and still schedule an event for event_handler.
    int ret = decode_on_event_thread(*qpack, 1, header_block, header_block_len, hdr, &event_handler);

    CAPTURE(ret);
    REQUIRE(event_handler.wait_for_events(1));
    REQUIRE(ret == 0);
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);

    MIMEField *last = hdr.field_find("n199");

    REQUIRE(last != nullptr);
    CHECK(last->value_get() == "v199");

    MIMEField *first = hdr.field_find("n000");

    REQUIRE(first != nullptr);
    CHECK(first->value_get() == "v000");

    hdr.destroy();
  }

  SECTION("a value that fails to decode gives the name back and fails the decoder")
  {
    // The name decodes. The value carries the huffman flag and a length of 8,
    // and an all-ones payload is not a decodable huffman sequence.
    const uint8_t bad_value[] = {0x43, 'b', 'a', 'd', 0x88, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

    QPACKTestAccess::read_encoder_stream(*qpack, bad_value, sizeof(bad_value));
    CHECK(QPACKTestAccess::water_level(*qpack) == water_level);

    HTTPHdr hdr;
    hdr.create(HTTPType::REQUEST);

    CHECK(decode_on_event_thread(*qpack, 1, header_block, header_block_len, hdr, &event_handler) < 0);
    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_FAILED);

    hdr.destroy();
  }
}

// Appends an Insert Without Name Reference with an empty value: 01 H <Name Length (5+)> <Name> H <Value Length (7+)>, the
// name not huffman coded.
static void
append_insert_without_name_ref_empty_value(std::vector<uint8_t> &instructions, std::string_view name)
{
  uint8_t buf[16];

  buf[0]   = 0x40;
  auto len = xpack_encode_integer(buf, buf + sizeof(buf), name.size(), 5);

  REQUIRE(len > 0);
  instructions.insert(instructions.end(), buf, buf + len);
  instructions.insert(instructions.end(), name.begin(), name.end());
  instructions.push_back(0x00);
}

// RFC 9204 Section 3.2.2 lets an insert reference a dynamic table entry that the
// same insert evicts. The referenced name has to survive that eviction rather
// than being copied over itself in the table's storage.
TEST_CASE("Insert With Name Reference to an entry the insert evicts", "[qpack-encoder-stream]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  // Room for one entry of each name below, 32 bytes of overhead included, but
  // not two.
  auto qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 0, MAX_FIELD_SIZE);

  std::string first(62, 'a');
  std::string second(91, '\0');

  for (size_t i = 0; i < second.size(); ++i) {
    second[i] = static_cast<char>('a' + i % 26);
  }

  // The second insert evicts the first and wraps the table's storage. The third
  // references the second by relative index 0 and evicts it in turn. An
  // absolute index 0 would resolve to the long evicted first entry instead.
  std::vector<uint8_t> instructions;

  append_set_dynamic_table_capacity(instructions, 128);
  append_insert_without_name_ref_empty_value(instructions, first);
  append_insert_without_name_ref_empty_value(instructions, second);
  instructions.push_back(0x80); // Insert With Name Reference, dynamic, relative index 0.
  instructions.push_back(0x00); // An empty, unencoded value.

  QPACKTestAccess::read_encoder_stream(*qpack, instructions.data(), instructions.size());

  // Required Insert Count 3, encoded as 3 mod 8 + 1 for a table of at most four
  // entries, Delta Base 0, then an Indexed Field Line on the dynamic table at
  // relative index 0, the third insert.
  const uint8_t header_block[] = {0x04, 0x00, 0x80};

  HTTPHdr hdr;
  hdr.create(HTTPType::REQUEST);

  int ret = decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler);

  CAPTURE(ret);
  REQUIRE(event_handler.wait_for_events(1));
  REQUIRE(ret == 0);
  CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
  CHECK(hdr.field_find(second) != nullptr);

  hdr.destroy();
}

/** A decode or two on one QPACK, with a cancel in between or not.
 *
 * Shared with the driver so that the state outlives the test if wait_for()
 * gives up while events are still queued.
 */
struct TestQPACKCancelCase {
  TestQPACKFixture      fixture;
  TestQPACKEventHandler other_handler;
  HTTPHdr               other_hdr;

  bool poison_decoder = false;
  bool second_stream  = false;
  bool cancel         = false;

  std::atomic<int>  decode_result{0};
  std::atomic<int>  cancel_result{-1};
  std::atomic<int>  cancel_after_delivery{-1};
  std::atomic<bool> done{false};

  TestQPACKCancelCase() { other_hdr.create(HTTPType::REQUEST); }
  ~TestQPACKCancelCase() { other_hdr.destroy(); }
};

/** Decode on streams 1 and maybe 5, maybe cancel stream 1, then look again.
 *
 * Everything runs on one event thread, so no report is delivered until the
 * first event returns. The second event is queued behind every report the
 * decodes scheduled, so by then each report has been delivered or withdrawn.
 */
class TestQPACKCancelDriver : public Continuation
{
public:
  explicit TestQPACKCancelDriver(std::shared_ptr<TestQPACKCancelCase> state)
    : Continuation(new_ProxyMutex()), _state(std::move(state))
  {
    SET_HANDLER(&TestQPACKCancelDriver::drive);
  }

  int
  drive(int /* event ATS_UNUSED */, Event * /* data ATS_UNUSED */)
  {
    // Required Insert Count 0, Delta Base 0, then :method GET from the static table.
    static const uint8_t header_block[] = {0x00, 0x00, 0xd1};
    // Insert With Name Reference to static index 99, one past the end of the 99-entry table.
    static const uint8_t bad_insert[] = {0xff, 0x24, 0x01, 'x'};

    TestQPACKCancelCase &s     = *this->_state;
    QPACK               &qpack = s.fixture.qpack;

    if (this->_started) {
      s.cancel_after_delivery = qpack.cancel(1);
      s.done                  = true;
      delete this;
      return 0;
    }

    if (s.poison_decoder) {
      QPACKTestAccess::read_encoder_stream(qpack, bad_insert, sizeof(bad_insert));
    }
    s.decode_result = qpack.decode(1, header_block, sizeof(header_block), s.fixture.hdr, &s.fixture.event_handler);
    if (s.second_stream) {
      qpack.decode(5, header_block, sizeof(header_block), s.other_hdr, &s.other_handler);
    }
    if (s.cancel) {
      s.cancel_result = qpack.cancel(1);
    }

    this->_started = true;
    this_ethread()->schedule_imm(this);
    return 0;
  }

private:
  std::shared_ptr<TestQPACKCancelCase> _state;
  bool                                 _started = false;
};

static std::shared_ptr<TestQPACKCancelCase>
run_cancel_case(bool cancel, bool second_stream = false, bool poison_decoder = false)
{
  auto state            = std::make_shared<TestQPACKCancelCase>();
  state->cancel         = cancel;
  state->second_stream  = second_stream;
  state->poison_decoder = poison_decoder;

  eventProcessor.all_ethreads[0]->schedule_imm(new TestQPACKCancelDriver(state));
  REQUIRE(wait_for(state->done));
  return state;
}

TEST_CASE("cancel() withdraws a stream's queued decode result", "[qpack-cancel]")
{
  SECTION("without a cancel the result is delivered")
  {
    // The control for the cases below: the handler does see a result that
    // nobody cancels, so a count of zero there means the cancel worked.
    auto s = run_cancel_case(false);

    CHECK(s->decode_result == 0);
    CHECK(s->fixture.event_handler.events_seen() == 1);
    CHECK(s->fixture.event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
    // Once delivered, the result is no longer QPACK's to cancel.
    CHECK(s->cancel_after_delivery == 0);
  }

  SECTION("a cancel before delivery withdraws the result")
  {
    auto s = run_cancel_case(true);

    CHECK(s->decode_result == 0);
    CHECK(s->cancel_result == 1);
    CHECK(s->fixture.event_handler.events_seen() == 0);
    CHECK(s->cancel_after_delivery == 0);
  }

  SECTION("a cancel leaves other streams' results alone")
  {
    auto s = run_cancel_case(true, true);

    CHECK(s->cancel_result == 1);
    CHECK(s->fixture.event_handler.events_seen() == 0);
    CHECK(s->other_handler.events_seen() == 1);
    CHECK(s->other_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
  }

  SECTION("without a cancel a decoder that failed still reports")
  {
    auto s = run_cancel_case(false, false, true);

    CHECK(s->decode_result == -1);
    CHECK(s->fixture.event_handler.events_seen() == 1);
    CHECK(s->fixture.event_handler.last_event() == QPACK_EVENT_DECODE_FAILED);
  }

  SECTION("a cancel withdraws a failed decoder's report too")
  {
    auto s = run_cancel_case(true, false, true);

    CHECK(s->decode_result == -1);
    CHECK(s->cancel_result == 1);
    CHECK(s->fixture.event_handler.events_seen() == 0);
  }
}

TEST_CASE("A cancelled blocked decode gives up its blocked stream slot", "[qpack-cancel]")
{
  // Required Insert Count 1, Delta Base 0, then an Indexed Field Line on the
  // dynamic table at relative index 0, which blocks while nothing is inserted.
  // The fixture's decoder allows one blocked stream, so a second blocked stream
  // is refused while the first still holds the slot.
  static const uint8_t blocked_header_block[] = {0x02, 0x00, 0x80};

  auto                  fixture = std::make_shared<TestQPACKFixture>();
  TestQPACKEventHandler second_handler;
  HTTPHdr               second_hdr;

  second_hdr.create(HTTPType::REQUEST);
  REQUIRE(decode_on_event_thread(fixture->qpack, 1, blocked_header_block, sizeof(blocked_header_block), fixture->hdr,
                                 &fixture->event_handler) == 1);

  SECTION("without a cancel the slot stays taken")
  {
    CHECK(decode_on_event_thread(fixture->qpack, 5, blocked_header_block, sizeof(blocked_header_block), second_hdr,
                                 &second_handler) == -2);
  }

  SECTION("a cancel frees the slot")
  {
    CHECK(run_on_event_thread([&] { return fixture->qpack.cancel(1); }) == 1);
    CHECK(decode_on_event_thread(fixture->qpack, 5, blocked_header_block, sizeof(blocked_header_block), second_hdr,
                                 &second_handler) == 1);
  }

  // The fixture's QPACK goes away before second_hdr does, and drops what is
  // still blocked on it.
  fixture.reset();
  second_hdr.destroy();
}

// Feeds encoder stream instructions on the event thread, where a decode they unblock or fail reports its result.
static void
read_encoder_stream_on_event_thread(QPACK &qpack, const uint8_t *instructions, size_t len)
{
  run_on_event_thread([&] {
    QPACKTestAccess::read_encoder_stream(qpack, instructions, len);
    return 0;
  });
}

// Builds encoder stream instructions that set the capacity of a table of at most four entries, then insert one entry with an
// empty value for each of @a names.
static std::vector<uint8_t>
inserts_into_128_byte_table(std::initializer_list<std::string_view> names, bool set_capacity = true)
{
  std::vector<uint8_t> instructions;

  if (set_capacity) {
    append_set_dynamic_table_capacity(instructions, 128);
  }
  for (auto name : names) {
    append_insert_without_name_ref_empty_value(instructions, name);
  }
  return instructions;
}

// Runs nothing on the event thread, so that any result an earlier call there scheduled has been delivered once it returns.
static void
drain_event_thread()
{
  run_on_event_thread([] { return 0; });
}

// A header block that references entries the encoder stream has not inserted yet waits until the Insert Count reaches its
// Required Insert Count (RFC 9204 Section 2.2.1), then decodes.
TEST_CASE("A blocked decode resumes once the encoder stream inserts what it references", "[qpack-blocked]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  // At most four entries, so an encoded Required Insert Count is the count mod 8, plus 1.
  auto    qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr hdr;

  hdr.create(HTTPType::REQUEST);

  SECTION("a block that needs one insert decodes after it")
  {
    // Required Insert Count 1, Delta Base 0, Indexed Field Line on the dynamic table at relative index 0.
    const uint8_t header_block[] = {0x02, 0x00, 0x80};

    REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 1);

    auto instructions = inserts_into_128_byte_table({"first"});

    read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(hdr.field_find("first") != nullptr);
  }

  SECTION("a block that needs two inserts stays blocked after the first and decodes after the second")
  {
    // Required Insert Count 2, Delta Base 0, Indexed Field Line on the dynamic table at relative index 0.
    const uint8_t header_block[] = {0x03, 0x00, 0x80};

    REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 1);

    auto instructions = inserts_into_128_byte_table({"first"});

    read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());
    drain_event_thread();
    CHECK(event_handler.events_seen() == 0);

    instructions = inserts_into_128_byte_table({"second"}, false);
    read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

    REQUIRE(event_handler.wait_for_events(1));
    CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(hdr.field_find("second") != nullptr);
    CHECK(hdr.field_find("first") == nullptr);
  }

  qpack.reset();
  hdr.destroy();
}

// An encoded Required Insert Count no conformant encoder could have sent is an error (RFC 9204 Section 4.5.1.1), not a reason
// to wait for more inserts.
TEST_CASE("A header block with an impossible Required Insert Count fails at once", "[qpack-blocked]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  // An encoded 1 reconstructs to a Required Insert Count of 0 while fewer than four entries have been inserted.
  const uint8_t header_block[] = {0x01, 0x00, 0x80};

  SECTION("with nothing inserted")
  {
    CHECK(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) < 0);
  }

  SECTION("with one entry inserted")
  {
    auto instructions = inserts_into_128_byte_table({"first"});

    read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());
    CHECK(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) < 0);
  }

  // Nothing waits on the encoder stream for the block, so it never decodes later either.
  auto instructions = inserts_into_128_byte_table({"second"});

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());
  drain_event_thread();
  CHECK(event_handler.events_seen() == 0);

  qpack.reset();
  hdr.destroy();
}

// The example of RFC 9204 Appendix B.2: a header block that references two entries through post-base indices before the
// encoder stream has inserted either.
TEST_CASE("The RFC 9204 Appendix B.2 header block decodes once both of its entries are inserted", "[qpack-blocked]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 220, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  // Required Insert Count 2, Base 0, then Indexed Field Lines with post-base indices 0 and 1.
  const uint8_t header_block[] = {0x03, 0x81, 0x10, 0x11};

  REQUIRE(decode_on_event_thread(*qpack, 4, header_block, sizeof(header_block), hdr, &event_handler) == 1);

  // Set Dynamic Table Capacity 220, then Insert With Name Reference to static :authority.
  const uint8_t insert_authority[] = {0x3f, 0xbd, 0x01, 0xc0, 0x0f, 'w', 'w', 'w', '.', 'e',
                                      'x',  'a',  'm',  'p',  'l',  'e', '.', 'c', 'o', 'm'};
  // Insert With Name Reference to static :path.
  const uint8_t insert_path[] = {0xc1, 0x0c, '/', 's', 'a', 'm', 'p', 'l', 'e', '/', 'p', 'a', 't', 'h'};

  read_encoder_stream_on_event_thread(*qpack, insert_authority, sizeof(insert_authority));
  drain_event_thread();
  CHECK(event_handler.events_seen() == 0);

  read_encoder_stream_on_event_thread(*qpack, insert_path, sizeof(insert_path));

  REQUIRE(event_handler.wait_for_events(1));
  CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);

  MIMEField *authority = hdr.field_find(":authority");

  REQUIRE(authority != nullptr);
  CHECK(authority->value_get() == "www.example.com");

  MIMEField *path = hdr.field_find(":path");

  REQUIRE(path != nullptr);
  CHECK(path->value_get() == "/sample/path");

  qpack.reset();
  hdr.destroy();
}

// A decoder that rejects an encoder stream instruction can never insert what a blocked decode is waiting for, so the blocked
// decode has to fail instead of waiting forever.
TEST_CASE("An invalid encoder stream instruction fails blocked decodes", "[qpack-blocked]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  // Required Insert Count 1, Delta Base 0, Indexed Field Line on the dynamic table at relative index 0.
  const uint8_t header_block[] = {0x02, 0x00, 0x80};

  REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 1);

  // Insert With Name Reference, static, index 99, one past the end of the 99-entry static table.
  const uint8_t insert_with_name_ref[] = {0xff, 0x24, 0x01, 'x'};

  read_encoder_stream_on_event_thread(*qpack, insert_with_name_ref, sizeof(insert_with_name_ref));

  REQUIRE(event_handler.wait_for_events(1));
  CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_FAILED);

  qpack.reset();
  hdr.destroy();
}

// RFC 9204 Section 3.2.3 starts the table at capacity 0, so an insert before any Set Dynamic Table Capacity does not fit and
// is an encoder stream error. So is a capacity above the maximum the decoder advertised (Section 4.3.1).
TEST_CASE("Inserts have to fit the capacity the encoder stream set", "[qpack-encoder-stream]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  // Required Insert Count 1, Delta Base 0, Indexed Field Line on the dynamic table at relative index 0.
  const uint8_t header_block[] = {0x02, 0x00, 0x80};

  REQUIRE(decode_on_event_thread(*qpack, 1, header_block, sizeof(header_block), hdr, &event_handler) == 1);

  std::vector<uint8_t> instructions;

  SECTION("an insert before any capacity is set")
  {
    instructions = inserts_into_128_byte_table({"first"}, false);
  }

  SECTION("a capacity above the advertised maximum")
  {
    append_set_dynamic_table_capacity(instructions, 129);
  }

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  REQUIRE(event_handler.wait_for_events(1));
  CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_FAILED);

  qpack.reset();
  hdr.destroy();
}

// The HEADERS frame that carried a blocked header block can be freed or reused before the decode is unblocked, so the decode
// has to work from its own copy.
TEST_CASE("A blocked decode does not depend on the caller's header block", "[qpack-blocked]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  auto header_block = std::make_unique<uint8_t[]>(3);

  header_block[0] = 0x03; // Required Insert Count 2.
  header_block[1] = 0x00; // Delta Base 0.
  header_block[2] = 0x80; // Indexed Field Line, dynamic, relative index 0.

  REQUIRE(decode_on_event_thread(*qpack, 1, header_block.get(), 3, hdr, &event_handler) == 1);
  header_block.reset();

  auto instructions = inserts_into_128_byte_table({"first", "second"});

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  REQUIRE(event_handler.wait_for_events(1));
  CHECK(event_handler.last_event() == QPACK_EVENT_DECODE_COMPLETE);
  CHECK(hdr.field_find("second") != nullptr);

  qpack.reset();
  hdr.destroy();
}

// Decodes @a header_block on stream 1, which must not block, and returns the event its result is reported with.
static int
decode_unblocked(QPACK &qpack, const std::vector<uint8_t> &header_block, HTTPHdr &hdr, TestQPACKEventHandler &event_handler)
{
  int const events_seen = event_handler.events_seen();

  REQUIRE(decode_on_event_thread(qpack, 1, header_block.data(), header_block.size(), hdr, &event_handler) == 0);
  REQUIRE(event_handler.wait_for_events(events_seen + 1));
  return event_handler.last_event();
}

// The prefix carries the Required Insert Count modulo twice the table's maximum entries (RFC 9204 Section 4.5.1.1). Once more
// entries than that have been inserted, the decoder has to unwrap it against its own Insert Count.
TEST_CASE("A wrapped Required Insert Count resolves against the Insert Count", "[qpack-required-insert-count]")
{
  // More than twice the four entries a 128 byte table holds at most.
  constexpr int INSERTS = 12;

  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  std::vector<uint8_t> instructions;

  append_set_dynamic_table_capacity(instructions, 128);
  for (int i = 0; i < INSERTS; ++i) {
    char name[8];

    snprintf(name, sizeof(name), "n%02d", i);
    append_insert_without_name_ref_empty_value(instructions, name);
  }
  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  // Required Insert Count 12, encoded as 12 mod 8 + 1, Delta Base 0, then Indexed Field Lines on the dynamic table at relative
  // indices 0 and 1, the last two inserts.
  CHECK(decode_unblocked(*qpack, {0x05, 0x00, 0x80, 0x81}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
  CHECK(hdr.field_find("n11") != nullptr);
  CHECK(hdr.field_find("n10") != nullptr);

  qpack.reset();
  hdr.destroy();
}

// With Sign 1, Base is the Required Insert Count minus Delta Base minus 1 (RFC 9204 Section 4.5.1.2), so a Delta Base as large
// as the Required Insert Count would make Base negative.
TEST_CASE("A negative Delta Base has to leave Base at zero or above", "[qpack-required-insert-count]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  auto instructions = inserts_into_128_byte_table({"first"});

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  SECTION("a Delta Base one less than the Required Insert Count makes Base 0")
  {
    // Required Insert Count 1, Sign 1 and Delta Base 0, then an Indexed Field Line with post-base index 0, the first insert.
    CHECK(decode_unblocked(*qpack, {0x02, 0x80, 0x10}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(hdr.field_find("first") != nullptr);
  }

  SECTION("a Delta Base equal to the Required Insert Count fails")
  {
    // Required Insert Count 1, Sign 1 and Delta Base 1. The static :method GET that follows is only reached if the prefix is
    // accepted.
    CHECK(decode_unblocked(*qpack, {0x02, 0x81, 0xd1}, hdr, event_handler) == QPACK_EVENT_DECODE_FAILED);
  }

  qpack.reset();
  hdr.destroy();
}

// Every dynamic table reference has to name an entry below the Required Insert Count (RFC 9204 Section 2.2.3), even one the
// table already holds.
TEST_CASE("A reference at or above the Required Insert Count fails", "[qpack-required-insert-count]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  // Both entries are in the table, but every header block below has a Required Insert Count of 1, so only the first may be
  // referenced.
  auto instructions = inserts_into_128_byte_table({"first", "second"});

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  SECTION("a relative index below it decodes")
  {
    // Required Insert Count 1, Sign 0 and Delta Base 1 for a Base of 2, then relative index 1, absolute index 0.
    CHECK(decode_unblocked(*qpack, {0x02, 0x01, 0x81}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(hdr.field_find("first") != nullptr);
  }

  SECTION("a relative index at it fails")
  {
    // Base 2 as above, then relative index 0, absolute index 1.
    CHECK(decode_unblocked(*qpack, {0x02, 0x01, 0x80}, hdr, event_handler) == QPACK_EVENT_DECODE_FAILED);
  }

  SECTION("a post-base index below it decodes")
  {
    // Required Insert Count 1, Sign 1 and Delta Base 0 for a Base of 0, then post-base index 0, absolute index 0.
    CHECK(decode_unblocked(*qpack, {0x02, 0x80, 0x10}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
    CHECK(hdr.field_find("first") != nullptr);
  }

  SECTION("a post-base index at it fails")
  {
    // Base 0 as above, then post-base index 1, absolute index 1.
    CHECK(decode_unblocked(*qpack, {0x02, 0x80, 0x11}, hdr, event_handler) == QPACK_EVENT_DECODE_FAILED);
  }

  CHECK(hdr.field_find("second") == nullptr);

  qpack.reset();
  hdr.destroy();
}

// Duplicate names the entry to copy by its index relative to the Insert Count (RFC 9204 Section 4.3.4), so only a Duplicate of
// an entry older than the newest tells a relative index from an absolute one.
TEST_CASE("Duplicate copies the entry its relative index names", "[qpack-encoder-stream]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  std::vector<uint8_t> instructions;

  append_set_dynamic_table_capacity(instructions, 128);
  append_insert_without_name_ref(instructions, "a", "1");
  append_insert_without_name_ref(instructions, "b", "2");
  instructions.push_back(0x01); // Duplicate relative index 1, the "a" entry.
  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  // Required Insert Count 3, encoded as 3 mod 8 + 1, Delta Base 0, then relative index 0, the copy.
  CHECK(decode_unblocked(*qpack, {0x04, 0x00, 0x80}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);

  MIMEField *copy = hdr.field_find("a");

  REQUIRE(copy != nullptr);
  CHECK(copy->value_get() == "1");
  CHECK(hdr.field_find("b") == nullptr);

  qpack.reset();
  hdr.destroy();
}

// A Section Acknowledgment goes on the decoder stream, and only for a field section that references the dynamic table (RFC
// 9204 Section 4.4.1).
TEST_CASE("Only a header block with a non-zero Required Insert Count is acknowledged", "[qpack-decoder-stream]")
{
  QUICApplicationDriver driver;
  TestQPACKEventHandler event_handler;
  auto                  qpack = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  HTTPHdr               hdr;

  hdr.create(HTTPType::REQUEST);

  auto instructions = inserts_into_128_byte_table({"first"});

  read_encoder_stream_on_event_thread(*qpack, instructions.data(), instructions.size());

  std::vector<uint8_t> expected_decoder_stream;

  SECTION("Required Insert Count 0")
  {
    // Required Insert Count 0, Delta Base 0, then the static :method GET.
    CHECK(decode_unblocked(*qpack, {0x00, 0x00, 0xd1}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
  }

  SECTION("Required Insert Count 1")
  {
    // Required Insert Count 1, Delta Base 0, then relative index 0, the first insert.
    CHECK(decode_unblocked(*qpack, {0x02, 0x00, 0x80}, hdr, event_handler) == QPACK_EVENT_DECODE_COMPLETE);
    // Section Acknowledgment for stream 1.
    expected_decoder_stream = {0x81};
  }

  std::vector<uint8_t> decoder_stream;
  std::vector<uint8_t> encoder_stream;

  run_on_event_thread([&] {
    decoder_stream = QPACKTestAccess::queued_decoder_stream_instructions(*qpack);
    encoder_stream = QPACKTestAccess::queued_encoder_stream_instructions(*qpack);
    return 0;
  });
  CHECK(decoder_stream == expected_decoder_stream);
  CHECK(encoder_stream.empty());

  qpack.reset();
  hdr.destroy();
}

namespace
{

int
encode_fields(QPACK &encoder, uint64_t stream_id, std::initializer_list<std::pair<std::string_view, std::string_view>> fields)
{
  HTTPHdr hdr;
  hdr.create(HTTPType::RESPONSE);
  for (auto [name, value] : fields) {
    MIMEField *field = hdr.field_create(name);
    hdr.field_attach(field);
    hdr.field_value_set(field, value);
  }

  MIOBuffer *header_block     = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  uint64_t   header_block_len = 0;
  int        ret              = encoder.encode(stream_id, hdr, header_block, header_block_len);

  free_MIOBuffer(header_block);
  hdr.destroy();
  return ret;
}

} // namespace

TEST_CASE("Encoder releases all dynamic table references on Section Acknowledgment", "[qpack-encoder-refs]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  QPACKTestAccess::set_dynamic_table_capacity(*encoder, 128);

  // Each entry takes 32 + 9 + 15 = 56 bytes, so two entries (112 bytes) fill the 128-byte table.
  REQUIRE(encode_fields(*encoder, 1,
                        {
                          {"x-entry-a", "0123456789abcde"},
                          {"x-entry-b", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // While stream 1 is unacknowledged, both entries remain referenced and cannot be evicted.
  REQUIRE(encode_fields(*encoder, 2,
                        {
                          {"x-entry-c", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // Section Acknowledgment for stream 1 (0x80 | 1) releases both references.
  const uint8_t ack_stream_1[] = {0x81};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_1, sizeof(ack_stream_1));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 2);

  // Now the table can evict the unreferenced entries and insert two new ones.
  REQUIRE(encode_fields(*encoder, 3,
                        {
                          {"x-entry-c", "0123456789abcde"},
                          {"x-entry-d", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 4);
}

TEST_CASE("Encoder tracks multiple field sections per stream in FIFO order", "[qpack-encoder-refs]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  QPACKTestAccess::set_dynamic_table_capacity(*encoder, 128);

  // A static-only section has Required Insert Count 0 and must not consume a future Section Acknowledgment.
  REQUIRE(encode_fields(*encoder, 4,
                        {
                          {":status", "100"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 0);

  // Two dynamic sections on the same stream (e.g., 1xx followed by final response), each taking 56 bytes.
  REQUIRE(encode_fields(*encoder, 4,
                        {
                          {"x-entry-a", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 1);
  REQUIRE(encode_fields(*encoder, 4,
                        {
                          {"x-entry-b", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // First Section Acknowledgment for stream 4 releases only the oldest section (entry 0).
  const uint8_t ack_stream_4[] = {0x84};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_4, sizeof(ack_stream_4));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 1);

  // Entry 0 can be evicted, but entry 1 is still referenced, so only one new 56-byte entry fits.
  REQUIRE(encode_fields(*encoder, 5,
                        {
                          {"x-entry-c", "0123456789abcde"},
                          {"x-entry-d", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 3);

  // Second Section Acknowledgment for stream 4 releases the second section (entry 1).
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_4, sizeof(ack_stream_4));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 2);

  // Acknowledge stream 5 as well, then two fresh entries fit by evicting both entry 1 and entry 2.
  const uint8_t ack_stream_5[] = {0x85};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_5, sizeof(ack_stream_5));
  REQUIRE(encode_fields(*encoder, 6,
                        {
                          {"x-entry-e", "0123456789abcde"},
                          {"x-entry-f", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 5);
}

TEST_CASE("Stream Cancellation releases all sections for a stream without advancing known received count", "[qpack-encoder-refs]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  QPACKTestAccess::set_dynamic_table_capacity(*encoder, 128);

  REQUIRE(encode_fields(*encoder, 8,
                        {
                          {"x-entry-a", "0123456789abcde"}
  }) == 0);
  REQUIRE(encode_fields(*encoder, 8,
                        {
                          {"x-entry-b", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // Stream Cancellation for stream 8 (0x40 | 8) releases both sections and leaves largest known received index at 0.
  const uint8_t cancel_stream_8[] = {0x48};
  QPACKTestAccess::read_decoder_stream(*encoder, cancel_stream_8, sizeof(cancel_stream_8));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 0);

  REQUIRE(encode_fields(*encoder, 9,
                        {
                          {"x-entry-c", "0123456789abcde"},
                          {"x-entry-d", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 4);
}

TEST_CASE("Encoder keeps a shared entry pinned until every referencing stream releases it", "[qpack-encoder-refs]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  QPACKTestAccess::set_dynamic_table_capacity(*encoder, 128);

  // Stream 1 inserts entry 0 and entry 1 (112 bytes total), taking one reference on each.
  REQUIRE(encode_fields(*encoder, 1,
                        {
                          {"x-entry-a", "0123456789abcde"},
                          {"x-entry-b", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // Stream 2 references entry 0 twice (exact match + repeated field), bringing entry 0's ref_count to 3.
  REQUIRE(encode_fields(*encoder, 2,
                        {
                          {"x-entry-a", "0123456789abcde"},
                          {"x-entry-a", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // Acknowledging only stream 1 leaves entry 0 still referenced by stream 2, so entry 0 cannot be evicted yet.
  const uint8_t ack_stream_1[] = {0x81};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_1, sizeof(ack_stream_1));
  REQUIRE(encode_fields(*encoder, 3,
                        {
                          {"x-entry-c", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 2);

  // Acknowledging stream 2 releases both of its references to entry 0; now entry 0 and entry 1 can both be evicted.
  const uint8_t ack_stream_2[] = {0x82};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_2, sizeof(ack_stream_2));
  REQUIRE(encode_fields(*encoder, 4,
                        {
                          {"x-entry-c", "0123456789abcde"},
                          {"x-entry-d", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 4);
}

TEST_CASE("Decoder stream processes multiple instructions in a single read", "[qpack-encoder-refs]")
{
  QUICApplicationDriver driver;
  auto                  encoder = std::make_unique<QPACK>(driver.get_connection(), UINT32_MAX, 128, 1, MAX_FIELD_SIZE);
  QPACKTestAccess::set_dynamic_table_capacity(*encoder, 128);

  // Fill the 128-byte table across two streams, then acknowledge both in one buffer.
  REQUIRE(encode_fields(*encoder, 1,
                        {
                          {"x-entry-a", "0123456789abcde"}
  }) == 0);
  REQUIRE(encode_fields(*encoder, 2,
                        {
                          {"x-entry-b", "0123456789abcde"}
  }) == 0);
  REQUIRE(QPACKTestAccess::entries_inserted(*encoder) == 2);

  const uint8_t ack_streams_1_and_2[] = {0x81, 0x82};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_streams_1_and_2, sizeof(ack_streams_1_and_2));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 2);

  // Both entries are now unreferenced and can be evicted by two new entries on streams 3 and 4.
  // Stream 4 also references entry 2 (x-entry-c) so entry 2 has ref_count == 2 (streams 3 and 4).
  REQUIRE(encode_fields(*encoder, 3,
                        {
                          {"x-entry-c", "0123456789abcde"}
  }) == 0);
  REQUIRE(encode_fields(*encoder, 4,
                        {
                          {"x-entry-c", "0123456789abcde"},
                          {"x-entry-d", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 4);

  // Stream Cancellation followed by a late Section Acknowledgment for stream 3 in one buffer must release
  // stream 3's reference only once, leaving entry 2 pinned by stream 4.
  const uint8_t cancel_then_ack_stream_3[] = {0x43, 0x83};
  QPACKTestAccess::read_decoder_stream(*encoder, cancel_then_ack_stream_3, sizeof(cancel_then_ack_stream_3));
  CHECK(QPACKTestAccess::largest_known_received_index(*encoder) == 2);

  REQUIRE(encode_fields(*encoder, 5,
                        {
                          {"x-entry-e", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 4);

  // Releasing stream 4 drops the remaining references so both entries can be evicted.
  const uint8_t ack_stream_4[] = {0x84};
  QPACKTestAccess::read_decoder_stream(*encoder, ack_stream_4, sizeof(ack_stream_4));
  REQUIRE(encode_fields(*encoder, 6,
                        {
                          {"x-entry-e", "0123456789abcde"},
                          {"x-entry-f", "0123456789abcde"}
  }) == 0);
  CHECK(QPACKTestAccess::entries_inserted(*encoder) == 6);
}
