/** @file

    Unit tests for HTTP2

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

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include "proxy/http2/HTTP2.h"
#include "iocore/eventsystem/IOBuffer.h"

#include "tsutil/PostScript.h"

#include <string>

TEST_CASE("Convert HTTPHdr", "[HTTP2]")
{
  HTTPParser     parser;
  ts::PostScript parser_defer([&]() -> void { http_parser_clear(&parser); });
  http_parser_init(&parser);

  SECTION("request")
  {
    const char request[] = "GET /index.html HTTP/1.1\r\n"
                           "Host: trafficserver.apache.org\r\n"
                           "User-Agent: foobar\r\n"
                           "\r\n";

    HTTPHdr        hdr_1;
    ts::PostScript hdr_1_defer([&]() -> void { hdr_1.destroy(); });
    hdr_1.create(HTTPType::REQUEST, HTTP_2_0);

    // parse
    const char *start = request;
    const char *end   = request + sizeof(request) - 1;
    hdr_1.parse_req(&parser, &start, end, true);

    // convert to HTTP/2
    http2_convert_header_from_1_1_to_2(&hdr_1);

    // check pseudo headers
    // :method
    {
      MIMEField *f = hdr_1.field_find(PSEUDO_HEADER_METHOD);
      REQUIRE(f != nullptr);
      std::string_view v = f->value_get();
      CHECK(v == "GET");
    }

    // :scheme
    {
      MIMEField *f = hdr_1.field_find(PSEUDO_HEADER_SCHEME);
      REQUIRE(f != nullptr);
      std::string_view v = f->value_get();
      CHECK(v == "https");
    }

    // :authority
    {
      MIMEField *f = hdr_1.field_find(PSEUDO_HEADER_AUTHORITY);
      REQUIRE(f != nullptr);
      std::string_view v = f->value_get();
      CHECK(v == "trafficserver.apache.org");
    }

    // :path
    {
      MIMEField *f = hdr_1.field_find(PSEUDO_HEADER_PATH);
      REQUIRE(f != nullptr);
      std::string_view v = f->value_get();
      CHECK(v == "/index.html");
    }

    // convert back to HTTP/1.1
    HTTPHdr        hdr_2;
    ts::PostScript hdr_2_defer([&]() -> void { hdr_2.destroy(); });
    hdr_2.create(HTTPType::REQUEST);
    hdr_2.copy(&hdr_1);

    http2_convert_header_from_2_to_1_1(&hdr_2);

    // dump
    char buf[1024]  = {0};
    int  bufindex   = 0;
    int  dumpoffset = 0;

    hdr_2.print(buf, sizeof(buf), &bufindex, &dumpoffset);

    // check
    CHECK_THAT(buf, Catch::Matchers::StartsWith("GET https://trafficserver.apache.org/index.html HTTP/1.1\r\n"
                                                "Host: trafficserver.apache.org\r\n"
                                                "User-Agent: foobar\r\n"
                                                "\r\n"));

    // Verify that conversion from HTTP/2 to HTTP/1.1 works correctly when the
    // HTTP/2 request contains a Host header.
    HTTPHdr        hdr_2_with_host;
    ts::PostScript hdr_2_with_host_defer([&]() -> void { hdr_2_with_host.destroy(); });
    hdr_2_with_host.create(HTTPType::REQUEST);
    hdr_2_with_host.copy(&hdr_1);

    MIMEField *host = hdr_2_with_host.field_create(static_cast<std::string_view>(MIME_FIELD_HOST));
    hdr_2_with_host.field_attach(host);
    std::string_view host_value = "bogus.host.com";
    host->value_set(hdr_2_with_host.m_heap, hdr_2_with_host.m_mime, host_value);

    http2_convert_header_from_2_to_1_1(&hdr_2_with_host);

    // dump
    memset(buf, 0, sizeof(buf));
    bufindex   = 0;
    dumpoffset = 0;

    hdr_2_with_host.print(buf, sizeof(buf), &bufindex, &dumpoffset);

    // check: Note that the Host will now be at the end of the Headers since we
    // added it above and it will remain there, albeit with the updated value
    // from the :authority header.
    CHECK_THAT(buf, Catch::Matchers::StartsWith("GET https://trafficserver.apache.org/index.html HTTP/1.1\r\n"
                                                "User-Agent: foobar\r\n"
                                                "Host: trafficserver.apache.org\r\n"
                                                "\r\n"));
  }

  SECTION("reject CRLF in header value")
  {
    const char request[] = "GET /index.html HTTP/1.1\r\n"
                           "Host: trafficserver.apache.org\r\n"
                           "User-Agent: foobar\r\n"
                           "\r\n";

    HTTPHdr        hdr;
    ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });
    hdr.create(HTTPType::REQUEST, HTTP_2_0);

    const char *start = request;
    const char *end   = request + sizeof(request) - 1;
    hdr.parse_req(&parser, &start, end, true);
    http2_convert_header_from_1_1_to_2(&hdr);

    MIMEField *evil = hdr.field_create("x-injected");
    hdr.field_attach(evil);
    evil->value_set(hdr.m_heap, hdr.m_mime, std::string_view{"safe\r\ninjected: evil"});

    HTTPHdr        hdr_out;
    ts::PostScript hdr_out_defer([&]() -> void { hdr_out.destroy(); });
    hdr_out.create(HTTPType::REQUEST);
    hdr_out.copy(&hdr);

    CHECK(http2_convert_header_from_2_to_1_1(&hdr_out) == ParseResult::ERROR);
  }

  SECTION("reject bare CR in header value")
  {
    const char request[] = "GET /index.html HTTP/1.1\r\n"
                           "Host: trafficserver.apache.org\r\n"
                           "\r\n";

    HTTPHdr        hdr;
    ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });
    hdr.create(HTTPType::REQUEST, HTTP_2_0);

    const char *start = request;
    const char *end   = request + sizeof(request) - 1;
    hdr.parse_req(&parser, &start, end, true);
    http2_convert_header_from_1_1_to_2(&hdr);

    MIMEField *evil = hdr.field_create("x-injected");
    hdr.field_attach(evil);
    evil->value_set(hdr.m_heap, hdr.m_mime, std::string_view{"before\rafter"});

    HTTPHdr        hdr_out;
    ts::PostScript hdr_out_defer([&]() -> void { hdr_out.destroy(); });
    hdr_out.create(HTTPType::REQUEST);
    hdr_out.copy(&hdr);

    CHECK(http2_convert_header_from_2_to_1_1(&hdr_out) == ParseResult::ERROR);
  }

  SECTION("reject bare LF in header value")
  {
    const char request[] = "GET /index.html HTTP/1.1\r\n"
                           "Host: trafficserver.apache.org\r\n"
                           "\r\n";

    HTTPHdr        hdr;
    ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });
    hdr.create(HTTPType::REQUEST, HTTP_2_0);

    const char *start = request;
    const char *end   = request + sizeof(request) - 1;
    hdr.parse_req(&parser, &start, end, true);
    http2_convert_header_from_1_1_to_2(&hdr);

    MIMEField *evil = hdr.field_create("x-injected");
    hdr.field_attach(evil);
    evil->value_set(hdr.m_heap, hdr.m_mime, std::string_view{"before\nafter"});

    HTTPHdr        hdr_out;
    ts::PostScript hdr_out_defer([&]() -> void { hdr_out.destroy(); });
    hdr_out.create(HTTPType::REQUEST);
    hdr_out.copy(&hdr);

    CHECK(http2_convert_header_from_2_to_1_1(&hdr_out) == ParseResult::ERROR);
  }

  SECTION("accept clean header value")
  {
    const char request[] = "GET /index.html HTTP/1.1\r\n"
                           "Host: trafficserver.apache.org\r\n"
                           "\r\n";

    HTTPHdr        hdr;
    ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });
    hdr.create(HTTPType::REQUEST, HTTP_2_0);

    const char *start = request;
    const char *end   = request + sizeof(request) - 1;
    hdr.parse_req(&parser, &start, end, true);
    http2_convert_header_from_1_1_to_2(&hdr);

    MIMEField *clean = hdr.field_create("x-clean");
    hdr.field_attach(clean);
    clean->value_set(hdr.m_heap, hdr.m_mime, std::string_view{"perfectly-fine-value"});

    HTTPHdr        hdr_out;
    ts::PostScript hdr_out_defer([&]() -> void { hdr_out.destroy(); });
    hdr_out.create(HTTPType::REQUEST);
    hdr_out.copy(&hdr);

    CHECK(http2_convert_header_from_2_to_1_1(&hdr_out) == ParseResult::DONE);
  }

  SECTION("response")
  {
    const char response[] = "HTTP/1.1 200 OK\r\n"
                            "Connection: close\r\n"
                            "\r\n";

    HTTPHdr        hdr_1;
    ts::PostScript hdr_1_defer([&]() -> void { hdr_1.destroy(); });
    hdr_1.create(HTTPType::RESPONSE, HTTP_2_0);

    // parse
    const char *start = response;
    const char *end   = response + sizeof(response) - 1;
    hdr_1.parse_resp(&parser, &start, end, true);

    // convert to HTTP/2
    http2_convert_header_from_1_1_to_2(&hdr_1);

    // check pseudo headers
    // :status
    {
      MIMEField *f = hdr_1.field_find(PSEUDO_HEADER_STATUS);
      REQUIRE(f != nullptr);
      std::string_view v = f->value_get();
      CHECK(v == "200");
    }

    // no connection header
    {
      MIMEField *f = hdr_1.field_find(static_cast<std::string_view>(MIME_FIELD_CONNECTION));
      CHECK(f == nullptr);
    }

    // convert to HTTP/1.1
    HTTPHdr        hdr_2;
    ts::PostScript hdr_2_defer([&]() -> void { hdr_2.destroy(); });
    hdr_2.create(HTTPType::REQUEST);
    hdr_2.copy(&hdr_1);

    http2_convert_header_from_2_to_1_1(&hdr_2);

    // dump
    char buf[1024]  = {0};
    int  bufindex   = 0;
    int  dumpoffset = 0;

    hdr_2.print(buf, sizeof(buf), &bufindex, &dumpoffset);

    // check
    REQUIRE(bufindex > 0);
    CHECK_THAT(buf, Catch::Matchers::StartsWith("HTTP/1.1 200 OK\r\n\r\n"));
  }
}

// Regression: Http2ConnectionState::rcv_continuation_frame accumulates
// the size of every CONTINUATION payload into stream->header_blocks_length, a uint32_t.
// Before the fix, the increment was performed without overflow checking, so a crafted
// sequence of CONTINUATION frames whose payloads sum to more than UINT32_MAX would
// wrap the accumulator, and the subsequent ats_realloc would allocate a buffer smaller
// than the pre-wrap offset that memcpy then writes to.
TEST_CASE("CONTINUATION header_blocks_length overflow guard", "[HTTP2]")
{
  SECTION("zero accumulator and zero payload do not overflow")
  {
    CHECK_FALSE(http2_continuation_length_would_overflow(0u, 0u));
  }

  SECTION("small additions do not overflow")
  {
    CHECK_FALSE(http2_continuation_length_would_overflow(0u, 16384u));
    CHECK_FALSE(http2_continuation_length_would_overflow(16384u, 16384u));
    CHECK_FALSE(http2_continuation_length_would_overflow(1u << 20, 1u << 20));
  }

  SECTION("sum that exactly fills uint32_t is allowed")
  {
    CHECK_FALSE(http2_continuation_length_would_overflow(UINT32_MAX, 0u));
    CHECK_FALSE(http2_continuation_length_would_overflow(0u, UINT32_MAX));
    CHECK_FALSE(http2_continuation_length_would_overflow(UINT32_MAX - 1u, 1u));
    CHECK_FALSE(http2_continuation_length_would_overflow(1u, UINT32_MAX - 1u));
  }

  SECTION("sum exceeding uint32_t by one wraps and must be rejected")
  {
    CHECK(http2_continuation_length_would_overflow(UINT32_MAX, 1u));
    CHECK(http2_continuation_length_would_overflow(1u, UINT32_MAX));
  }

  SECTION("realistic attack shape: prior bytes plus a max HTTP/2 frame payload")
  {
    constexpr uint32_t max_frame_payload = (1u << 24) - 1u;
    CHECK(http2_continuation_length_would_overflow(UINT32_MAX - max_frame_payload + 1u, max_frame_payload));
    CHECK_FALSE(http2_continuation_length_would_overflow(UINT32_MAX - max_frame_payload, max_frame_payload));
  }
}

namespace
{
constexpr int64_t MAX_WINDOW     = HTTP2_MAX_WINDOW_SIZE;     ///< The largest window RFC 9113 allows, 2^31-1.
constexpr int64_t INITIAL_WINDOW = HTTP2_INITIAL_WINDOW_SIZE; ///< The window a stream starts with by default.

constexpr bool OVERFLOWS = true;  ///< The change takes the window past 2^31-1.
constexpr bool FITS      = false; ///< The window stays within 2^31-1.

struct InitialWindowChangeCase {
  char const *description;    ///< What the case exercises.
  int64_t     window;         ///< The stream window before the change.
  int64_t     delta;          ///< The INITIAL_WINDOW_SIZE change: new value less old.
  bool        would_overflow; ///< Whether the change must be rejected.
};
} // namespace

TEST_CASE("INITIAL_WINDOW_SIZE change stream window overflow", "[HTTP2]")
{
  auto const test = GENERATE(values<InitialWindowChangeCase>({
    {"raising the initial window to the maximum",        INITIAL_WINDOW,              MAX_WINDOW - INITIAL_WINDOW,     FITS     },
    {"raising the initial window one past the maximum",  INITIAL_WINDOW,              MAX_WINDOW - INITIAL_WINDOW + 1, OVERFLOWS},
    {"raising a window already at the maximum",          MAX_WINDOW,                  1,                               OVERFLOWS},
    {"raising a negative window",                        -INITIAL_WINDOW,             MAX_WINDOW,                      FITS     },
    {"raising the most negative window",                 -MAX_WINDOW,                 MAX_WINDOW,                      FITS     },
    {"lowering a window at the maximum by one",          MAX_WINDOW,                  -1,                              FITS     },
    {"lowering a window at the maximum by the default",  MAX_WINDOW,                  -INITIAL_WINDOW,                 FITS     },
    {"the full-range raise from an empty window",        0,                           MAX_WINDOW,                      FITS     },
    {"the full-range raise from a one-byte window",      1,                           MAX_WINDOW,                      OVERFLOWS},
    {"the full-range lowering from the maximum",         MAX_WINDOW,                  -MAX_WINDOW,                     FITS     },
    {"a window updated to the maximum, then raised",     MAX_WINDOW,                  MAX_WINDOW - INITIAL_WINDOW,     OVERFLOWS},
    {"a window updated near the maximum, one past it",   MAX_WINDOW - INITIAL_WINDOW, INITIAL_WINDOW + 1,              OVERFLOWS},
    {"a window updated near the maximum, exactly to it", MAX_WINDOW - INITIAL_WINDOW, INITIAL_WINDOW,                  FITS     },
  }));
  CAPTURE(test.description, test.window, test.delta);

  CHECK(http2_initial_window_change_would_overflow(test.window, test.delta) == test.would_overflow);
}

namespace
{
constexpr bool REOPENS         = true;  ///< The window rose from <= 0 to > 0.
constexpr bool DOES_NOT_REOPEN = false; ///< The window was open before, or is still <= 0.

struct WindowReopenCase {
  char const *description;  ///< What the case exercises.
  int64_t     before;       ///< The window before the change.
  int64_t     after;        ///< The window after the change.
  bool        was_reopened; ///< Whether the change must re-drive sending.
};
} // namespace

TEST_CASE("A flow-control window reopens on rising from <= 0 to > 0", "[HTTP2]")
{
  auto const test = GENERATE(values<WindowReopenCase>({
    {"an empty window raised by one",                  0,               1,          REOPENS        },
    {"an empty window raised to the maximum",          0,               MAX_WINDOW, REOPENS        },
    {"a negative window raised past 0",                -INITIAL_WINDOW, 1,          REOPENS        },
    {"the most negative window raised to the maximum", -MAX_WINDOW,     MAX_WINDOW, REOPENS        },
    {"an empty window left empty",                     0,               0,          DOES_NOT_REOPEN},
    {"a negative window raised but still negative",    -INITIAL_WINDOW, -1,         DOES_NOT_REOPEN},
    {"a negative window raised to 0",                  -INITIAL_WINDOW, 0,          DOES_NOT_REOPEN},
    {"an open window raised",                          1,               2,          DOES_NOT_REOPEN},
    {"an open window raised to the maximum",           INITIAL_WINDOW,  MAX_WINDOW, DOES_NOT_REOPEN},
    {"an open window lowered to 0",                    1,               0,          DOES_NOT_REOPEN},
  }));
  CAPTURE(test.description, test.before, test.after);

  CHECK(http2_window_was_reopened(test.before, test.after) == test.was_reopened);
}

TEST_CASE("The header blocks limit is double the header list size", "[HTTP2]")
{
  CHECK(http2_max_header_blocks_length(0) == 0);
  CHECK(http2_max_header_blocks_length(32768) == 65536);
  CHECK(http2_max_header_blocks_length(UINT32_MAX / 2) == UINT32_MAX - 1);
  CHECK(http2_max_header_blocks_length(UINT32_MAX / 2 + 1) == UINT32_MAX);
  CHECK(http2_max_header_blocks_length(UINT32_MAX) == UINT32_MAX);
}

namespace
{
// Print a header into a buffer of 4 KB blocks the same way Http2Stream::send_headers
// does, so that a header larger than one block is split across blocks.
void
print_into_blocks(HTTPHdr &hdr, MIOBuffer *buffer)
{
  int bufindex;
  int dumpoffset = 0;
  int done, tmp;

  do {
    bufindex             = 0;
    tmp                  = dumpoffset;
    IOBufferBlock *block = buffer->get_current_block();
    if (!block) {
      buffer->add_block();
      block = buffer->get_current_block();
    }
    done        = hdr.print(block->end(), block->write_avail(), &bufindex, &tmp);
    dumpoffset += bufindex;
    buffer->fill(bufindex);
    if (!done) {
      buffer->add_block();
    }
  } while (!done);
}
} // namespace

TEST_CASE("Parse a header split across IOBuffer blocks at EOF", "[HTTP2]")
{
  // A bodyless HTTP/2 response is handed to the HttpSM along with EOS, so it is
  // parsed with eof set. Every field must still parse when the printed header
  // spans several blocks and a field is cut at a block boundary.
  std::string const large_value(6000, 'v');
  std::string const pad_value(400, 'p');

  HTTPParser     parser;
  ts::PostScript parser_defer([&]() -> void { http_parser_clear(&parser); });
  http_parser_init(&parser);

  MIOBuffer      *buffer = new_MIOBuffer(BUFFER_SIZE_INDEX_4K);
  ts::PostScript  buffer_defer([&]() -> void { free_MIOBuffer(buffer); });
  IOBufferReader *reader = buffer->alloc_reader();

  SECTION("response")
  {
    std::string text = "HTTP/1.1 302 Found\r\n"
                       "Location: https://example.com/landing\r\n";
    for (int i = 0; i < 3; ++i) {
      text += "X-Pad-" + std::to_string(i) + ": " + pad_value + "\r\n";
    }
    text += "Content-Security-Policy: " + large_value + "\r\n";
    for (int i = 3; i < 6; ++i) {
      text += "X-Pad-" + std::to_string(i) + ": " + pad_value + "\r\n";
    }
    text += "Content-Length: 0\r\n\r\n";

    HTTPHdr        origin;
    ts::PostScript origin_defer([&]() -> void { origin.destroy(); });
    origin.create(HTTPType::RESPONSE);
    char const *start = text.data();
    REQUIRE(origin.parse_resp(&parser, &start, text.data() + text.size(), true) == ParseResult::DONE);
    http_parser_clear(&parser);
    http_parser_init(&parser);

    print_into_blocks(origin, buffer);
    REQUIRE(reader->read_avail() == static_cast<int64_t>(text.size()));
    REQUIRE(reader->block_read_avail() < reader->read_avail());

    HTTPHdr        parsed;
    ts::PostScript parsed_defer([&]() -> void { parsed.destroy(); });
    parsed.create(HTTPType::RESPONSE);
    int bytes_used = 0;
    REQUIRE(parsed.parse_resp(&parser, reader, &bytes_used, true) == ParseResult::DONE);
    CHECK(bytes_used == static_cast<int>(text.size()));
    CHECK(parsed.status_get() == HTTPStatus::MOVED_TEMPORARILY);
    CHECK(parsed.fields_count() == 9);
    CHECK(parsed.value_get("Content-Security-Policy"sv) == large_value);
    CHECK(parsed.value_get("X-Pad-5"sv) == pad_value);
  }

  SECTION("field ends at a block boundary")
  {
    std::string const prefix = "HTTP/1.1 204 No Content\r\nX-Pad: ";
    std::string       text   = prefix + std::string(4096 - prefix.size() - 2, 'p') + "\r\n";
    REQUIRE(text.size() == 4096);
    text += "X-Next: next\r\n\r\n";

    HTTPHdr        origin;
    ts::PostScript origin_defer([&]() -> void { origin.destroy(); });
    origin.create(HTTPType::RESPONSE);
    char const *start = text.data();
    REQUIRE(origin.parse_resp(&parser, &start, text.data() + text.size(), true) == ParseResult::DONE);
    http_parser_clear(&parser);
    http_parser_init(&parser);

    print_into_blocks(origin, buffer);
    REQUIRE(reader->read_avail() == static_cast<int64_t>(text.size()));
    REQUIRE(reader->block_read_avail() == 4096);

    HTTPHdr        parsed;
    ts::PostScript parsed_defer([&]() -> void { parsed.destroy(); });
    parsed.create(HTTPType::RESPONSE);
    int bytes_used = 0;
    REQUIRE(parsed.parse_resp(&parser, reader, &bytes_used, true) == ParseResult::DONE);
    CHECK(bytes_used == static_cast<int>(text.size()));
    CHECK(parsed.value_get("X-Next"sv) == "next");
  }

  SECTION("request")
  {
    std::string text  = "GET /index.html HTTP/1.1\r\n"
                        "Host: example.com\r\n";
    text             += "Cookie: " + large_value + "\r\n";
    text             += "X-Pad: " + pad_value + "\r\n\r\n";

    HTTPHdr        client;
    ts::PostScript client_defer([&]() -> void { client.destroy(); });
    client.create(HTTPType::REQUEST);
    char const *start = text.data();
    REQUIRE(client.parse_req(&parser, &start, text.data() + text.size(), true) == ParseResult::DONE);
    http_parser_clear(&parser);
    http_parser_init(&parser);

    print_into_blocks(client, buffer);
    REQUIRE(reader->read_avail() == static_cast<int64_t>(text.size()));
    REQUIRE(reader->block_read_avail() < reader->read_avail());

    HTTPHdr        parsed;
    ts::PostScript parsed_defer([&]() -> void { parsed.destroy(); });
    parsed.create(HTTPType::REQUEST);
    int bytes_used = 0;
    REQUIRE(parsed.parse_req(&parser, reader, &bytes_used, true) == ParseResult::DONE);
    CHECK(bytes_used == static_cast<int>(text.size()));
    CHECK(parsed.value_get("Cookie"sv) == large_value);
    CHECK(parsed.value_get("X-Pad"sv) == pad_value);
  }
}

namespace
{
std::string
hpack_literal(std::string_view name, std::string_view value)
{
  std::string out;

  out += '\0';
  out += static_cast<char>(name.size());
  out += name;
  out += static_cast<char>(value.size());
  out += value;
  return out;
}

// Mirrors Http2Stream::decode_header_blocks() and send_headers() up to, but not including, the HTTP/1 re-parse.
bool
is_rejected_before_reparse(std::string_view name, std::string_view value)
{
  std::string block = hpack_literal(":method", "GET") + hpack_literal(":scheme", "https") +
                      hpack_literal(":authority", "example.com") + hpack_literal(":path", "/") + hpack_literal(name, value);
  HpackHandle    handle(HTTP2_HEADER_TABLE_SIZE);
  HTTPHdr        hdr;
  ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });

  hdr.create(HTTPType::REQUEST);
  if (http2_decode_header_blocks(&hdr, reinterpret_cast<const uint8_t *>(block.data()), block.size(), nullptr, handle, false,
                                 HTTP2_HEADER_TABLE_SIZE, 131072, false) != Http2ErrorCode::HTTP2_ERROR_NO_ERROR) {
    return true;
  }
  return http2_convert_header_from_2_to_1_1(&hdr) == ParseResult::ERROR;
}

// send_headers() prints a trailer without converting it, so decoding is the only check before the re-parse.
bool
is_trailer_rejected_before_reparse(std::string_view name, std::string_view value)
{
  std::string    block = hpack_literal(name, value);
  HpackHandle    handle(HTTP2_HEADER_TABLE_SIZE);
  HTTPHdr        hdr;
  ts::PostScript hdr_defer([&]() -> void { hdr.destroy(); });

  hdr.create(HTTPType::REQUEST);
  return http2_decode_header_blocks(&hdr, reinterpret_cast<const uint8_t *>(block.data()), block.size(), nullptr, handle, true,
                                    HTTP2_HEADER_TABLE_SIZE, 131072, false) != Http2ErrorCode::HTTP2_ERROR_NO_ERROR;
}
} // namespace

TEST_CASE("Malformed HTTP/2 fields are rejected before the HTTP/1 re-parse", "[HTTP2]")
{
  struct Field {
    std::string_view name;
    std::string_view value;
  };

  SECTION("clean field is accepted")
  {
    CHECK_FALSE(is_rejected_before_reparse("x-clean", "v"));
  }

  SECTION("colon in name")
  {
    constexpr Field fields[] = {
      {"transfer-encoding:chunked", ""       },
      {"transfer-encoding:",        "chunked"},
      {"host:example.net",          ""       },
      {"content-length:99",         ""       },
      {"x:bc",                      "v"      },
    };

    for (auto [name, value] : fields) {
      CAPTURE(name, value);
      CHECK(is_rejected_before_reparse(name, value));
    }
  }

  SECTION("control or whitespace in name")
  {
    constexpr Field fields[] = {
      {"x\r\ntransfer-encoding",    "chunked"},
      {"x\ny",                      "v"      },
      {"x\ry",                      "v"      },
      {std::string_view{"x\0y", 3}, "v"      },
      {"x y",                       "v"      },
    };

    for (auto [name, value] : fields) {
      CAPTURE(name, value);
      CHECK(is_rejected_before_reparse(name, value));
    }
  }

  SECTION("control character in value")
  {
    constexpr Field fields[] = {
      {"x", "a\r\ntransfer-encoding: chunked"},
      {"x", "a\nb"                           },
      {"x", "a\rb"                           },
      {"x", std::string_view{"a\0b", 3}      },
    };

    for (auto [name, value] : fields) {
      CAPTURE(name, value);
      CHECK(is_rejected_before_reparse(name, value));
    }
  }

  SECTION("clean trailer is accepted")
  {
    CHECK_FALSE(is_trailer_rejected_before_reparse("x-clean", "v"));
  }

  SECTION("colon in trailer name")
  {
    CHECK(is_trailer_rejected_before_reparse("transfer-encoding:chunked", ""));
  }

  SECTION("control character in trailer value")
  {
    constexpr Field fields[] = {
      {"x", "a\r\ntransfer-encoding: chunked"},
      {"x", "a\nb"                           },
      {"x", "a\rb"                           },
      {"x", std::string_view{"a\0b", 3}      },
    };

    for (auto [name, value] : fields) {
      CAPTURE(name, value);
      CHECK(is_trailer_rejected_before_reparse(name, value));
    }
  }
}
