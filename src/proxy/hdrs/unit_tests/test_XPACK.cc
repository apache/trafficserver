/** @file

  Catch based unit tests for XPACK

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

#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "proxy/hdrs/XPACK.h"
#include "proxy/hdrs/HuffmanCodec.h"

static constexpr int      BUFSIZE_FOR_REGRESSION_TEST = 128;
static constexpr uint64_t MAX_FIELD_SIZE              = 32768;

std::string
get_long_string(int size)
{
  std::string s(size, '0');
  auto        p = s.data();
  for (int i = 0; i < size; ++i) {
    p[i] = '0' + (i % 10);
  }
  return s;
}

TEST_CASE("XPACK_Integer", "[xpack]")
{
  // [RFC 7541] C.1. Integer Representation Examples
  static const struct {
    uint32_t raw_integer;
    uint8_t *encoded_field;
    int      encoded_field_len;
    int      prefix;
  } integer_test_case[] = {
    {10,   (uint8_t *)"\x0a",         1, 5},
    {1337, (uint8_t *)"\x1F\x9A\x0A", 3, 5},
    {42,   (uint8_t *)R"(*)",         1, 8}
  };

  SECTION("Encoding")
  {
    for (const auto &i : integer_test_case) {
      uint8_t buf[BUFSIZE_FOR_REGRESSION_TEST] = {0};

      int len = xpack_encode_integer(buf, buf + BUFSIZE_FOR_REGRESSION_TEST, i.raw_integer, i.prefix);

      REQUIRE(len > 0);
      REQUIRE(len == i.encoded_field_len);
      REQUIRE(memcmp(buf, i.encoded_field, static_cast<size_t>(i.encoded_field_len)) == 0);
    }
  }

  SECTION("Decoding")
  {
    for (const auto &i : integer_test_case) {
      uint64_t actual = 0;
      int      len    = xpack_decode_integer(actual, i.encoded_field, i.encoded_field + i.encoded_field_len, i.prefix);

      REQUIRE(len == i.encoded_field_len);
      REQUIRE(actual == i.raw_integer);
    }
  }

  SECTION("Decoding rejects integer overflow")
  {
    const uint8_t encoded_field[] = {0x1f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
    uint64_t      actual          = 0;
    int64_t       len             = xpack_decode_integer(actual, encoded_field, encoded_field + sizeof(encoded_field), 5);

    REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
  }

  SECTION("Decoding rejects overlong integer encodings")
  {
    const uint8_t encoded_field[] = {0x1f, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00};
    uint64_t      actual          = 0;
    int64_t       len             = xpack_decode_integer(actual, encoded_field, encoded_field + sizeof(encoded_field), 5);

    REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
  }
}

TEST_CASE("XPACK_String", "[xpack]")
{
  // Example: custom-key: custom-header
  const static struct {
    char    *raw_string;
    uint32_t raw_string_len;
    uint8_t *encoded_field;
    int      encoded_field_len;
  } string_test_case[] = {
    {(char *)"",                        0,
     (uint8_t *)"\x0"
                "",                                                                                     1 },
    {(char *)"custom-key",              10,
     (uint8_t *)"\xA"
                "custom-key",                                                                           11},
    {(char *)"",                        0,
     (uint8_t *)"\x80"
                "",                                                                                     1 },
    {(char *)"custom-key",              10,
     (uint8_t *)"\x88"
                "\x25\xa8\x49\xe9\x5b\xa9\x7d\x7f",                                                     9 },
    {(char *)"cw Times New Roman_σ=1", 23,
     (uint8_t *)"\x95"
                "\x27\x85\x37\x9a\x92\xa1\x4d\x25\xf0\xa6\xd3\xd2\x3a\xa2\xff\xff\xf6\xff\xff\x44\x01", 22},
    {(char *)"\xff\xff\xff\xff",        4,
     (uint8_t *)"\x04"
                "\xff\xff\xff\xff",                                                                     5 },
    {(char *)"XZ",                      2,
     (uint8_t *)"\x02"
                "XZ",                                                                                   3 },
    {(char *)"a",                       1,
     (uint8_t *)"\x01"
                "a",                                                                                    2 },
    {(char *)"aaa",                     3,
     (uint8_t *)"\x82"
                "\x18\xc7",                                                                             3 },
    {(char *)"BCDEFGHIX",               9,
     (uint8_t *)"\x88"
                "\xbb\x7a\xfe\x0c\x38\xb1\xe4\xfc",                                                     9 },
  };

  SECTION("Encoding")
  {
    for (unsigned int i = 2; i < sizeof(string_test_case) / sizeof(string_test_case[0]); i++) {
      uint8_t buf[BUFSIZE_FOR_REGRESSION_TEST] = {0};
      int64_t len = xpack_encode_string(buf, buf + BUFSIZE_FOR_REGRESSION_TEST, string_test_case[i].raw_string,
                                        string_test_case[i].raw_string_len);

      REQUIRE(len > 0);
      REQUIRE(len == string_test_case[i].encoded_field_len);
      REQUIRE(memcmp(buf, string_test_case[i].encoded_field, static_cast<size_t>(string_test_case[i].encoded_field_len)) == 0);
    }
  }

  SECTION("Decoding")
  {
    for (const auto &i : string_test_case) {
      Arena    arena;
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len =
        xpack_decode_string(arena, &actual, actual_len, i.encoded_field, i.encoded_field + i.encoded_field_len, MAX_FIELD_SIZE);

      REQUIRE(len == i.encoded_field_len);
      REQUIRE(actual_len == i.raw_string_len);
      REQUIRE(memcmp(actual, i.raw_string, i.raw_string_len) == 0);
    }
  }

  SECTION("failed huffman decoding releases the temporary area")
  {
    // 0x88 is the huffman flag plus a length of 8. An all-ones payload is not a
    // decodable huffman sequence, so huffman_decode() fails after the temporary
    // area has already been allocated out of the arena.
    uint8_t bad_huffman[]   = "\x88\xff\xff\xff\xff\xff\xff\xff\xff";
    int     bad_huffman_len = 9;

    Arena arena;

    // Arena::free() walks the block list with `while (b->next)`, so it never
    // inspects the last block. Put the arena past its first block, otherwise
    // nothing can be observed to rewind at all.
    for (int i = 0; i < 40; ++i) {
      arena.str_alloc(64);
    }

    // Arena has no water level accessor, so use the address str_alloc() hands
    // back as the proxy for it.
    char *baseline = arena.str_alloc(1);
    arena.str_free(baseline);

    for (int i = 0; i < 100; ++i) {
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len = xpack_decode_string(arena, &actual, actual_len, bad_huffman, bad_huffman + bad_huffman_len, MAX_FIELD_SIZE);

      REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
    }

    // Had the failed decodes left their temporary areas outstanding, the water
    // level would have advanced once per failure and this would not match.
    // Compared as void * so a mismatch is reported as an address.
    REQUIRE(static_cast<void *>(arena.str_alloc(1)) == static_cast<void *>(baseline));
  }

  SECTION("outputs are written only on success")
  {
    uint8_t bad_huffman[]   = "\x88\xff\xff\xff\xff\xff\xff\xff\xff";
    int     bad_huffman_len = 9;
    // The length prefix announces ten octets but only four follow.
    uint8_t truncated[]   = {0x0a, 'c', 'u', 's', 't'};
    int     truncated_len = 5;

    Arena    arena;
    char     sentinel   = '\0';
    char    *actual     = &sentinel;
    uint64_t actual_len = 42;

    // Fails after the temporary area was allocated out of the arena ...
    REQUIRE(xpack_decode_string(arena, &actual, actual_len, bad_huffman, bad_huffman + bad_huffman_len, MAX_FIELD_SIZE) ==
            XPACK_ERROR_COMPRESSION_ERROR);
    CHECK(static_cast<void *>(actual) == static_cast<void *>(&sentinel));
    CHECK(actual_len == 42);

    // ... and before anything was allocated.
    REQUIRE(xpack_decode_string(arena, &actual, actual_len, truncated, truncated + truncated_len, MAX_FIELD_SIZE) ==
            XPACK_ERROR_COMPRESSION_ERROR);
    CHECK(static_cast<void *>(actual) == static_cast<void *>(&sentinel));
    CHECK(actual_len == 42);
  }

  SECTION("max_string_len enforcement")
  {
    // "custom-key" (10 bytes), non-huffman encoded: length byte 0x0a + raw string
    uint8_t encoded[]   = "\x0a"
                          "custom-key";
    int     encoded_len = 11;

    SECTION("exact limit allows decoding")
    {
      Arena    arena;
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len        = xpack_decode_string(arena, &actual, actual_len, encoded, encoded + encoded_len, 10);

      REQUIRE(len == encoded_len);
      REQUIRE(actual_len == 10);
      REQUIRE(memcmp(actual, "custom-key", 10) == 0);
    }

    SECTION("limit below string length rejects")
    {
      Arena    arena;
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len        = xpack_decode_string(arena, &actual, actual_len, encoded, encoded + encoded_len, 9);

      REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
    }

    SECTION("zero limit rejects non-empty string")
    {
      Arena    arena;
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len        = xpack_decode_string(arena, &actual, actual_len, encoded, encoded + encoded_len, 0);

      REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
    }

    SECTION("huffman-encoded string checked against limit")
    {
      // "custom-key" huffman-encoded: 0x88 (huffman flag + length 8) + 8 bytes
      uint8_t huff_encoded[]   = "\x88\x25\xa8\x49\xe9\x5b\xa9\x7d\x7f";
      int     huff_encoded_len = 9;

      SECTION("limit above encoded length allows")
      {
        Arena    arena;
        char    *actual     = nullptr;
        uint64_t actual_len = 0;
        int      len        = xpack_decode_string(arena, &actual, actual_len, huff_encoded, huff_encoded + huff_encoded_len, 8);

        REQUIRE(len == huff_encoded_len);
        REQUIRE(actual_len == 10);
        REQUIRE(memcmp(actual, "custom-key", 10) == 0);
      }

      SECTION("limit below encoded length rejects")
      {
        Arena    arena;
        char    *actual     = nullptr;
        uint64_t actual_len = 0;
        int      len        = xpack_decode_string(arena, &actual, actual_len, huff_encoded, huff_encoded + huff_encoded_len, 7);

        REQUIRE(len == XPACK_ERROR_COMPRESSION_ERROR);
      }
    }

    SECTION("empty string with any limit succeeds")
    {
      uint8_t  empty_encoded[] = "\x0";
      Arena    arena;
      char    *actual     = nullptr;
      uint64_t actual_len = 0;
      int      len        = xpack_decode_string(arena, &actual, actual_len, empty_encoded, empty_encoded + 1, 0);

      REQUIRE(len == 1);
      REQUIRE(actual_len == 0);
    }
  }

  SECTION("Zero-size Dynamic Table")
  {
    XpackDynamicTable dt(0);
    XpackLookupResult result;

    REQUIRE(dt.size() == 0);
    REQUIRE(dt.maximum_size() == 0);
    REQUIRE(dt.is_empty());
    REQUIRE(dt.count() == 0);
    result = dt.lookup("", "");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);
    result = dt.lookup_relative("", "");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);

    // There is no head entry to count a relative index back from.
    const char *name      = nullptr;
    size_t      name_len  = 0;
    const char *value     = nullptr;
    size_t      value_len = 0;

    result = dt.lookup_relative(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);
  }

  SECTION("Dynamic Table")
  {
    constexpr uint16_t MAX_SIZE = 128;
    XpackDynamicTable  dt(MAX_SIZE);
    XpackLookupResult  result;
    const char        *name      = nullptr;
    size_t             name_len  = 0;
    const char        *value     = nullptr;
    size_t             value_len = 0;

    // Check the initial state
    REQUIRE(dt.size() == 0);
    REQUIRE(dt.maximum_size() == MAX_SIZE);
    REQUIRE(dt.is_empty());
    REQUIRE(dt.count() == 0);
    result = dt.lookup(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup_relative("missing", "value");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);

    // Insert one entry
    dt.insert_entry("name1", "value1");
    REQUIRE(dt.size() == strlen("name1") + strlen("value1") + 32);
    REQUIRE(dt.maximum_size() == MAX_SIZE);
    REQUIRE(dt.count() == 1);
    REQUIRE(dt.largest_index() == 0);
    result = dt.lookup(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name1"));
    REQUIRE(memcmp(name, "name1", name_len) == 0);
    REQUIRE(value_len == strlen("value1"));
    REQUIRE(memcmp(value, "value1", value_len) == 0);
    result = dt.lookup(dt.largest_index() + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup_relative("missing", "value1");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);

    result = dt.lookup(MAX_SIZE - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);

    // Insert one more entry
    dt.insert_entry("name2", "value2");
    REQUIRE(dt.size() == strlen("name1") + strlen("value1") + 32 + strlen("name2") + strlen("value2") + 32);
    REQUIRE(dt.maximum_size() == MAX_SIZE);
    REQUIRE(dt.count() == 2);
    REQUIRE(dt.largest_index() == 1);
    result = dt.lookup(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name1"));
    REQUIRE(memcmp(name, "name1", name_len) == 0);
    REQUIRE(value_len == strlen("value1"));
    REQUIRE(memcmp(value, "value1", value_len) == 0);
    result = dt.lookup(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name2"));
    REQUIRE(memcmp(name, "name2", name_len) == 0);
    REQUIRE(value_len == strlen("value2"));
    REQUIRE(memcmp(value, "value2", value_len) == 0);
    result = dt.lookup(dt.largest_index() + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup_relative(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name2"));
    REQUIRE(memcmp(name, "name2", name_len) == 0);
    REQUIRE(value_len == strlen("value2"));
    REQUIRE(memcmp(value, "value2", value_len) == 0);
    result = dt.lookup_relative(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name1"));
    REQUIRE(memcmp(name, "name1", name_len) == 0);
    REQUIRE(value_len == strlen("value1"));
    REQUIRE(memcmp(value, "value1", value_len) == 0);
    result = dt.lookup_relative(dt.count(), &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup_relative("name2", "value2");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(result.index == 0);
    result = dt.lookup_relative("name1", "value1");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(result.index == 1);
    result = dt.lookup_relative("missing", "value2");
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(result.index == 0);
    result = dt.lookup(MAX_SIZE - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(MAX_SIZE + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);

    // Insert one more entry (this should evict the first entry)
    dt.insert_entry("name3", "value3");
    REQUIRE(dt.size() == strlen("name2") + strlen("value2") + 32 + strlen("name3") + strlen("value3") + 32);
    REQUIRE(dt.maximum_size() == MAX_SIZE);
    REQUIRE(dt.count() == 2);
    REQUIRE(dt.largest_index() == 2);
    result = dt.lookup(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name2"));
    REQUIRE(memcmp(name, "name2", name_len) == 0);
    REQUIRE(value_len == strlen("value2"));
    REQUIRE(memcmp(value, "value2", value_len) == 0);
    result = dt.lookup(2, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name3"));
    REQUIRE(memcmp(name, "name3", name_len) == 0);
    REQUIRE(value_len == strlen("value3"));
    REQUIRE(memcmp(value, "value3", value_len) == 0);
    result = dt.lookup(dt.largest_index() + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup_relative(0, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name3"));
    REQUIRE(memcmp(name, "name3", name_len) == 0);
    REQUIRE(value_len == strlen("value3"));
    REQUIRE(memcmp(value, "value3", value_len) == 0);
    result = dt.lookup_relative(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name2"));
    REQUIRE(memcmp(name, "name2", name_len) == 0);
    REQUIRE(value_len == strlen("value2"));
    REQUIRE(memcmp(value, "value2", value_len) == 0);

    // Insert one more entry (this should evict all existing entries)
    std::string field_4 = get_long_string(40);
    dt.insert_entry(field_4, field_4); // 80 bytes. _head should now be 0.
    REQUIRE(dt.size() == 2 * field_4.length() + 32);
    REQUIRE(dt.maximum_size() == MAX_SIZE);
    REQUIRE(dt.count() == 1);
    REQUIRE(dt.largest_index() == 3);
    result = dt.lookup(3, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == field_4.length());
    REQUIRE(memcmp(name, field_4.data(), name_len) == 0);
    REQUIRE(value_len == field_4.length());
    REQUIRE(memcmp(value, field_4.data(), value_len) == 0);
    result = dt.lookup(dt.largest_index() - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    result = dt.lookup(dt.largest_index(), &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    result = dt.lookup(dt.largest_index() + 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);

    // Update the maximum size to the current used size (this should not evict anything).
    size_t current_size = dt.size();
    dt.update_maximum_size(current_size);
    REQUIRE(dt.size() == current_size);
    REQUIRE(dt.maximum_size() == current_size);
    REQUIRE(dt.count() == 1);
    REQUIRE(dt.largest_index() == 3);
    result = dt.lookup(3, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == field_4.length());
    REQUIRE(memcmp(name, field_4.data(), name_len) == 0);
    REQUIRE(value_len == field_4.length());
    REQUIRE(memcmp(value, field_4.data(), value_len) == 0);

    // Expand the maximum size (this should not evict anything).
    constexpr uint16_t LARGER_MAX_SIZE = 4096;
    dt.update_maximum_size(LARGER_MAX_SIZE);
    REQUIRE(dt.size() == current_size);
    REQUIRE(dt.maximum_size() == LARGER_MAX_SIZE);
    REQUIRE(dt.count() == 1);
    // Note that largest_index must always be preserved across all resizes and evictions.
    REQUIRE(dt.largest_index() == 3);
    result = dt.lookup(dt.largest_index(), &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == field_4.length());
    REQUIRE(memcmp(name, field_4.data(), name_len) == 0);
    REQUIRE(value_len == field_4.length());
    REQUIRE(memcmp(value, field_4.data(), value_len) == 0);

    // Add a new entry and make sure the existing valid entry is not overwritten.
    std::string field_5 = get_long_string(100);
    dt.insert_entry(field_5, field_5);
    REQUIRE(dt.count() == 2);
    REQUIRE(dt.size() == 2 * field_4.length() + 32 + 2 * field_5.length() + 32);
    result = dt.lookup(dt.largest_index() - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == field_4.length());
    REQUIRE(memcmp(name, field_4.data(), name_len) == 0);
    REQUIRE(value_len == field_4.length());
    REQUIRE(memcmp(value, field_4.data(), value_len) == 0);
    result = dt.lookup(dt.largest_index(), &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == field_5.length());
    REQUIRE(memcmp(name, field_5.data(), name_len) == 0);
    REQUIRE(value_len == field_5.length());
    REQUIRE(memcmp(value, field_5.data(), value_len) == 0);

    // Update (shrink) the maximum size to 0 (this should evict everything)
    auto const previous_largest_index = dt.largest_index();
    dt.update_maximum_size(0);
    REQUIRE(dt.size() == 0);
    REQUIRE(dt.maximum_size() == 0);
    REQUIRE(dt.is_empty());
    REQUIRE(dt.count() == 0);
    for (auto i = 0u; i <= previous_largest_index; ++i) {
      result = dt.lookup(i, &name, &name_len, &value, &value_len);
      REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    }

    // Update the maximum size to a new value.
    dt.update_maximum_size(LARGER_MAX_SIZE);
    REQUIRE(dt.size() == 0);
    REQUIRE(dt.maximum_size() == LARGER_MAX_SIZE);
    REQUIRE(dt.is_empty());
    REQUIRE(dt.count() == 0);

    // Insert a new item.
    dt.insert_entry("name1", "value1");
    REQUIRE(dt.maximum_size() == LARGER_MAX_SIZE);
    REQUIRE(dt.count() == 1);
    // Note that indexing will continue from the last index, despite eviction.
    REQUIRE(dt.largest_index() == 5);
    // The old index values should not match.
    result = dt.lookup(dt.largest_index() - 1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::NONE);
    // The last inserted item should still exist though.
    result = dt.lookup(dt.largest_index(), &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(name_len == strlen("name1"));
    REQUIRE(memcmp(name, "name1", name_len) == 0);
    REQUIRE(value_len == strlen("value1"));
    REQUIRE(memcmp(value, "value1", value_len) == 0);

    // Insert an oversized item. The previous item should be evicted.
    dt.insert_entry("", UINT32_MAX, "", UINT32_MAX); // This should not cause a buffer over run
    REQUIRE(dt.size() == 0);
    REQUIRE(dt.maximum_size() == 4096);
    REQUIRE(dt.is_empty());
    REQUIRE(dt.count() == 0);

    // Test to insert 10k random size entries. The sizes only have to vary, so
    // weak randomness is sufficient here.
    for (int i = 0; i < 10000; i++) {
      // coverity[dont_call]
      int name_size = rand() % 20000;
      // coverity[dont_call]
      int value_size = rand() % 20000;

      std::string name  = get_long_string(name_size);
      std::string value = get_long_string(value_size);

      dt.insert_entry(name, value);
    }
  }

  SECTION("Dynamic Table keeps a referenced entry when making space")
  {
    struct ReferencedEntryCase {
      char const *description;  ///< Which of the two entries is referenced.
      uint32_t    index;        ///< The index of the referenced entry.
      uint32_t    entries_kept; ///< How many entries the failed insert leaves in the table.
    };

    auto const test = GENERATE(values<ReferencedEntryCase>({
      {"oldest entry referenced", 0, 2},
      {"newest entry referenced", 1, 1},
    }));
    CAPTURE(test.description, test.index);

    // "nameN", "valueN" and the 32 bytes that every entry adds.
    constexpr uint32_t ENTRY_SIZE = 5 + 6 + 32;

    XpackDynamicTable dt(128);
    const char       *name      = nullptr;
    size_t            name_len  = 0;
    const char       *value     = nullptr;
    size_t            value_len = 0;

    REQUIRE(dt.insert_entry("name0", "value0").index == 0);
    REQUIRE(dt.insert_entry("name1", "value1").index == 1);
    dt.ref_entry(test.index);

    // Both entries would have to go to make room for this one. Eviction stops
    // before the referenced entry, so the insert fails and that entry stays.
    std::string const large = get_long_string(40);
    REQUIRE(dt.insert_entry(large, large).match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(dt.count() == test.entries_kept);
    REQUIRE(dt.size() == test.entries_kept * ENTRY_SIZE);

    XpackLookupResult result = dt.lookup(test.index, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(std::string_view(name, name_len) == "name" + std::to_string(test.index));
    REQUIRE(std::string_view(value, value_len) == "value" + std::to_string(test.index));

    // Once nothing refers to it, the same insert succeeds.
    dt.unref_entry(test.index);
    REQUIRE(dt.insert_entry(large, large).index == 2);
    REQUIRE(dt.count() == 1);
    REQUIRE(dt.size() == 2 * large.length() + 32);
  }

  SECTION("Dynamic Table whose size does not divide 2^32")
  {
    // The entry slots form a ring sized by how many entries fit in the table. Older entries are found by stepping back from the
    // newest, and that step has to wrap within the ring for any size, not only for powers of two.
    XpackDynamicTable dt(220);
    const char       *name      = nullptr;
    size_t            name_len  = 0;
    const char       *value     = nullptr;
    size_t            value_len = 0;

    REQUIRE(dt.insert_entry("name0", "value0").index == 0);
    REQUIRE(dt.insert_entry("name1", "value1").index == 1);
    REQUIRE(dt.entries_inserted() == 2);

    XpackLookupResult result = dt.lookup(0, &name, &name_len, &value, &value_len);

    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(std::string_view(name, name_len) == "name0");
    REQUIRE(std::string_view(value, value_len) == "value0");

    result = dt.lookup_relative(1, &name, &name_len, &value, &value_len);
    REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(std::string_view(name, name_len) == "name0");
  }

  SECTION("Dynamic Table full of minimum-size entries")
  {
    // An entry with an empty name and value takes 32 bytes, the least any entry can, so a 4096 byte table holds at most 128 of
    // them. Insert enough to replace the table's contents several times and check that every entry the size allows is still
    // there.
    constexpr uint32_t MAX_SIZE    = 4096;
    constexpr uint32_t MAX_ENTRIES = MAX_SIZE / 32;
    XpackDynamicTable  dt(MAX_SIZE);
    const char        *name      = nullptr;
    size_t             name_len  = 0;
    const char        *value     = nullptr;
    size_t             value_len = 0;

    for (uint32_t i = 0; i < 5 * MAX_ENTRIES + 7; ++i) {
      REQUIRE(dt.insert_entry("", "").index == i);
      REQUIRE(dt.count() == std::min(i + 1, MAX_ENTRIES));
      REQUIRE(dt.size() == 32 * dt.count());
    }

    uint32_t const newest = dt.largest_index();
    for (uint32_t i = 0; i < MAX_ENTRIES; ++i) {
      REQUIRE(dt.lookup(newest - i, &name, &name_len, &value, &value_len).match_type == XpackLookupResult::MatchType::EXACT);
      REQUIRE(dt.lookup_relative(i, &name, &name_len, &value, &value_len).match_type == XpackLookupResult::MatchType::EXACT);
    }
    REQUIRE(dt.lookup(newest - MAX_ENTRIES, &name, &name_len, &value, &value_len).match_type == XpackLookupResult::MatchType::NONE);
  }

  SECTION("Dynamic Table keeps its entries when the maximum size grows")
  {
    // Evict some entries from a small table so the survivors are not the first ones inserted, then grow the table and check that
    // the existing entries survive and that the larger table can hold as many entries as its new size allows.
    XpackDynamicTable dt(128);
    const char       *name      = nullptr;
    size_t            name_len  = 0;
    const char       *value     = nullptr;
    size_t            value_len = 0;

    for (uint32_t i = 0; i < 7; ++i) {
      std::string const n = "n" + std::to_string(i);
      // "nX" plus an empty value is 34 bytes, so only three of them fit in 128 bytes.
      REQUIRE(dt.insert_entry(n, "").index == i);
    }
    REQUIRE(dt.count() == 3);

    constexpr uint32_t LARGER_MAX_SIZE = 4096;
    REQUIRE(dt.update_maximum_size(LARGER_MAX_SIZE));
    REQUIRE(dt.count() == 3);
    REQUIRE(dt.largest_index() == 6);
    for (uint32_t i = 4; i <= 6; ++i) {
      XpackLookupResult const result = dt.lookup(i, &name, &name_len, &value, &value_len);
      REQUIRE(result.match_type == XpackLookupResult::MatchType::EXACT);
      REQUIRE(std::string_view(name, name_len) == "n" + std::to_string(i));
    }
    REQUIRE(dt.lookup("n5", "").index == 5);

    // The three 34 byte entries leave room for (4096 - 102) / 32 = 124 more minimum-size entries without an eviction.
    for (uint32_t i = 0; i < 124; ++i) {
      dt.insert_entry("", "");
    }
    REQUIRE(dt.count() == 127);
    XpackLookupResult const oldest = dt.lookup(4, &name, &name_len, &value, &value_len);
    REQUIRE(oldest.match_type == XpackLookupResult::MatchType::EXACT);
    REQUIRE(std::string_view(name, name_len) == "n4");

    // The next one evicts the oldest entry.
    dt.insert_entry("", "");
    REQUIRE(dt.count() == 127);
    REQUIRE(dt.lookup(4, &name, &name_len, &value, &value_len).match_type == XpackLookupResult::MatchType::NONE);
  }

  SECTION("Zero-size Dynamic Table that grows")
  {
    // A table built with no capacity holds nothing until its maximum size is raised, and then holds as many entries as the new
    // size allows.
    XpackDynamicTable dt(0);
    REQUIRE(dt.insert_entry("name", "value").match_type == XpackLookupResult::MatchType::NONE);
    REQUIRE(dt.is_empty());

    REQUIRE(dt.update_maximum_size(1024));
    for (uint32_t i = 0; i < 1024 / 32; ++i) {
      REQUIRE(dt.insert_entry("", "").index == i);
    }
    REQUIRE(dt.count() == 1024 / 32);
    REQUIRE(dt.size() == 1024);
  }
}

// Return a 110 character string.
std::string
get_long_string(std::string_view prefix)
{
  return std::string(prefix) + std::string("0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789"
                                           "0123456789");
}

TEST_CASE("XpackDynamicTableStorage", "[xpack]")
{
  constexpr uint16_t       MAX_SIZE = 100;
  XpackDynamicTableStorage storage{MAX_SIZE};

  // First write.
  auto const name1   = get_long_string("name1");
  auto const value1  = get_long_string("value1");
  auto const offset1 = storage.write(name1.data(), 25, value1.data(), 25);
  REQUIRE(offset1 == 0);
  char const *name  = nullptr;
  char const *value = nullptr;
  storage.read(offset1, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name1.data(), 25) == 0);
  REQUIRE(memcmp(value, value1.data(), 25) == 0);

  // Second write.
  auto const name2   = get_long_string("name2");
  auto const value2  = get_long_string("value2");
  auto const offset2 = storage.write(name2.data(), 25, value2.data(), 25);
  REQUIRE(offset2 == 50);
  storage.read(offset2, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name2.data(), 25) == 0);
  REQUIRE(memcmp(value, value2.data(), 25) == 0);

  // Third write - exceed size and enter into the overwrite threshold.
  auto const name3   = get_long_string("name3");
  auto const value3  = get_long_string("value3");
  auto const offset3 = storage.write(name3.data(), 25, value3.data(), 25);
  REQUIRE(offset3 == 100);
  storage.read(offset3, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name3.data(), 25) == 0);
  REQUIRE(memcmp(value, value3.data(), 25) == 0);

  // Note that the offset will now wrap back around to 0 since we've exceeded MAX_SIZE.
  auto const name4   = get_long_string("name4");
  auto const value4  = get_long_string("value4");
  auto const offset4 = storage.write(name4.data(), 25, value4.data(), 25);
  REQUIRE(offset4 == 0);
  storage.read(offset4, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name4.data(), 25) == 0);
  REQUIRE(memcmp(value, value4.data(), 25) == 0);

  // Test expanding capacity. Note that we start at offset2 since the data at
  // offset1 will be overwritten.
  uint32_t reoffset2 = 0, reoffset3 = 0, reoffset4 = 0;
  {
    ExpandCapacityContext context{storage, 200};
    REQUIRE(context.ok_to_expand());
    reoffset2 = context.copy_field(offset2, 50);
    // Note that the offsets will now be shifted, starting from 0 now.
    REQUIRE(reoffset2 == 0);
    reoffset3 = context.copy_field(offset3, 50);
    REQUIRE(reoffset3 == 50);
    reoffset4 = context.copy_field(offset4, 50);
    REQUIRE(reoffset4 == 100);
  } // context goes out of scope and finishes the expansion phase.

  storage.read(reoffset2, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name2.data(), 25) == 0);
  REQUIRE(memcmp(value, value2.data(), 25) == 0);
  storage.read(reoffset3, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name3.data(), 25) == 0);
  REQUIRE(memcmp(value, value3.data(), 25) == 0);
  storage.read(reoffset4, &name, 25, &value, 25);
  REQUIRE(memcmp(name, name4.data(), 25) == 0);
  REQUIRE(memcmp(value, value4.data(), 25) == 0);

  // Test shrinking capacity. This should be rejected via ok_to_expand().
  {
    ExpandCapacityContext context{storage, 0};
    REQUIRE(!context.ok_to_expand());
  } // context goes out of scope and finishes the expansion phase.
}
