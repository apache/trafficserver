/** @file

   Catch-based tests for reading the persistent stats snapshot in RecMessage.cc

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
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../P_RecFile.h"
#include "../P_RecMessage.h"
#include "../P_RecUtils.h"
#include "records/RecCore.h"
#include "test_Diags.h"
#include "tscore/ink_align.h"
#include "tscore/ink_memory.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <unistd.h>

using Catch::Matchers::ContainsSubstring;

namespace
{
std::filesystem::path
snap_path(const char *name)
{
  return std::filesystem::temp_directory_path() / (std::string("test_RecMessage.") + std::to_string(getpid()) + "." + name);
}

// Write a snapshot laid out the way RecSnapFileWrite() does: version bytes, then the message.
void
write_snap(const std::filesystem::path &path, const void *msg, size_t len)
{
  const char    version[VERSION_HDR_SIZE] = {'V', '1', '0', '0', '\0'};
  std::ofstream out(path, std::ios::binary | std::ios::trunc);

  out.write(version, sizeof(version));
  out.write(static_cast<const char *>(msg), len);
}

std::vector<std::string> &
warnings()
{
  return static_cast<CatchDiags *>(diags())->messages;
}

// The one warning logged since warnings() was last cleared, or a note of how many there were instead.
std::string
only_warning()
{
  return warnings().size() == 1 ? warnings().front() : std::to_string(warnings().size()) + " warnings";
}

// Every rejection names its reason in parentheses. Matching it ties each test to the check that rejected its input,
// not to some later check that the same input also fails.
Catch::Matchers::StringContainsMatcher
gives_reason(const std::string &why)
{
  return ContainsSubstring("(" + why + ")");
}

// A snapshot the reader cannot use drops every persistent stat, so the reader must say which file it refused and why.
// Returns that warning, "snapshot accepted" if the read succeeded, or how many warnings there were.
std::string
rejected_read_warning(const std::filesystem::path &path)
{
  warnings().clear();
  if (RecMessage *msg = RecMessageReadFromDisk(path.c_str()); msg != nullptr) {
    ats_free(msg);
    return "snapshot accepted";
  }
  return only_warning();
}
} // namespace

TEST_CASE("RecMessageReadFromDisk reads back what RecMessageWriteToDisk wrote", "[librecords][RecMessage]")
{
  auto      path = snap_path("roundtrip");
  RecRecord rec;

  RecRecordInit(&rec);
  rec.rec_type     = RECT_PROCESS;
  rec.data_type    = RECD_INT;
  rec.name         = "proxy.process.test.snapshot";
  rec.data.rec_int = 42;

  RecMessage *out = RecMessageMarshal_Realloc(RecMessageAlloc(RECG_NULL), &rec);
  REQUIRE(RecMessageWriteToDisk(out, path.c_str()) == REC_ERR_OKAY);
  RecMessageFree(out);

  RecMessage *in = RecMessageReadFromDisk(path.c_str());
  REQUIRE(in != nullptr);

  RecMessageItr itr;
  RecRecord    *got = nullptr;
  REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(std::string(got->name) == rec.name);
  CHECK(got->data.rec_int == 42);
  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);

  ats_free(in);
  std::filesystem::remove(path);
}

TEST_CASE("RecMessageReadFromDisk rejects a corrupt snapshot header", "[librecords][RecMessage]")
{
  RecMessageHdr hdr{};

  // Each of these fails the header check against the file, which must catch it before the message is read.
  SECTION("garbage in every header field")
  {
    const int msg_type = 16;

    std::memcpy(&hdr.msg_type, &msg_type, sizeof(msg_type));
    hdr.o_start = 1 << 24;
    hdr.o_write = 16;
    hdr.o_end   = 0;
  }
  SECTION("negative start offset")
  {
    hdr.o_start = -8;
    hdr.o_write = hdr.o_end = sizeof(RecMessageHdr);
  }
  SECTION("start offset past the header")
  {
    hdr.o_start = sizeof(RecMessageHdr) + 4096;
    hdr.o_write = hdr.o_end = hdr.o_start + 64;
  }
  SECTION("end offset before the start offset")
  {
    hdr.o_start = sizeof(RecMessageHdr);
    hdr.o_write = hdr.o_end = 8;
  }
  SECTION("end offset past the end of the file")
  {
    hdr.o_start = sizeof(RecMessageHdr);
    hdr.o_write = hdr.o_end = hdr.o_start + 4096;
    hdr.entries             = 1;
  }

  auto path = snap_path("corrupt");
  write_snap(path, &hdr, sizeof(hdr));
  CHECK_THAT(rejected_read_warning(path), ContainsSubstring(path.string()) && gives_reason("header does not match the file"));
  std::filesystem::remove(path);
}

TEST_CASE("RecMessageReadFromDisk rejects a truncated header", "[librecords][RecMessage]")
{
  RecMessageHdr hdr{};

  hdr.o_start = sizeof(RecMessageHdr);
  hdr.o_write = hdr.o_end = sizeof(RecMessageHdr);

  auto path = snap_path("truncated");
  write_snap(path, &hdr, sizeof(hdr) / 2);
  CHECK_THAT(rejected_read_warning(path), ContainsSubstring(path.string()) && gives_reason("truncated header"));
  std::filesystem::remove(path);
}

TEST_CASE("RecMessageReadFromDisk warns when it cannot open the snapshot", "[librecords][RecMessage]")
{
  // A regular file in place of a directory fails the open with ENOTDIR, whatever the user's permissions.
  auto parent = snap_path("notadir");
  auto path   = parent / "records.snap";

  std::ofstream(parent).put('x');
  CHECK_THAT(rejected_read_warning(path), ContainsSubstring(path.string()) && gives_reason("cannot open it"));
  std::filesystem::remove(parent);
}

TEST_CASE("RecMessageReadFromDisk is quiet when there is no snapshot", "[librecords][RecMessage]")
{
  auto path = snap_path("missing");

  std::filesystem::remove(path);
  warnings().clear();
  CHECK(RecMessageReadFromDisk(path.c_str()) == nullptr);
  CHECK(warnings().empty());
}

namespace
{
RecMessage *
marshal_records(int count, const char *name = "proxy.process.test.snapshot")
{
  RecMessage *msg = RecMessageAlloc(RECG_NULL);

  for (int i = 0; i < count; ++i) {
    RecRecord rec;

    RecRecordInit(&rec);
    rec.rec_type     = RECT_PROCESS;
    rec.data_type    = RECD_INT;
    rec.name         = name;
    rec.data.rec_int = i;
    msg              = RecMessageMarshal_Realloc(msg, &rec);
  }
  return msg;
}

RecMessageEleHdr *
first_element(RecMessage *msg)
{
  return reinterpret_cast<RecMessageEleHdr *>(reinterpret_cast<char *>(msg) + msg->o_start);
}

RecRecord *
element_record(RecMessageEleHdr *eh)
{
  return reinterpret_cast<RecRecord *>(reinterpret_cast<char *>(eh) + sizeof(RecMessageEleHdr));
}

RecMessage *
write_and_read(RecMessage *msg, const std::filesystem::path &path)
{
  REQUIRE(RecMessageWriteToDisk(msg, path.c_str()) == REC_ERR_OKAY);
  RecMessageFree(msg);

  warnings().clear();
  RecMessage *in = RecMessageReadFromDisk(path.c_str());
  REQUIRE(in != nullptr);
  // The header is good, so any warning a test sees after this comes from the element it broke.
  REQUIRE(warnings().empty());
  return in;
}
} // namespace

TEST_CASE("RecMessageUnmarshalNext walks every element of a valid snapshot", "[librecords][RecMessage]")
{
  auto        path = snap_path("walk");
  RecMessage *msg  = RecMessageAlloc(RECG_NULL);
  RecRecord   rec;

  // An int, a float and a counter, so the data type bound must admit RECD_COUNTER, the last stored type. The stat kind
  // test below walks a string.
  RecRecordInit(&rec);
  rec.rec_type     = RECT_PROCESS;
  rec.data_type    = RECD_INT;
  rec.name         = "proxy.process.test.int";
  rec.data.rec_int = 7;
  msg              = RecMessageMarshal_Realloc(msg, &rec);

  RecRecordInit(&rec);
  rec.rec_type       = RECT_PROCESS;
  rec.data_type      = RECD_FLOAT;
  rec.name           = "proxy.process.test.float";
  rec.data.rec_float = 2.5;
  msg                = RecMessageMarshal_Realloc(msg, &rec);

  RecRecordInit(&rec);
  rec.rec_type         = RECT_PROCESS;
  rec.data_type        = RECD_COUNTER;
  rec.name             = "proxy.process.test.counter";
  rec.data.rec_counter = 11;
  msg                  = RecMessageMarshal_Realloc(msg, &rec);

  RecMessage   *in = write_and_read(msg, path);
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(std::string(got->name) == "proxy.process.test.int");
  CHECK(got->data.rec_int == 7);

  REQUIRE(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(std::string(got->name) == "proxy.process.test.float");
  CHECK(got->data.rec_float == 2.5);

  REQUIRE(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(std::string(got->name) == "proxy.process.test.counter");
  CHECK(got->data.rec_counter == 11);

  // The walk ends because every entry was read, not because an element was rejected.
  CHECK(itr.next == in->entries);
  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
  CHECK(warnings().empty());

  ats_free(in);
  std::filesystem::remove(path);
}

TEST_CASE("RecMessageUnmarshalNext stops at an element that does not fit the snapshot", "[librecords][RecMessage]")
{
  auto          path = snap_path("elements");
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  SECTION("an entry with no element after the header")
  {
    RecMessageHdr hdr{};

    hdr.o_start = sizeof(RecMessageHdr);
    hdr.o_write = hdr.o_end = sizeof(RecMessageHdr);
    hdr.entries             = 1;
    write_snap(path, &hdr, sizeof(hdr));

    warnings().clear();
    RecMessage *in = RecMessageReadFromDisk(path.c_str());
    REQUIRE(in != nullptr);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("element outside the snapshot"));
    ats_free(in);
  }
  SECTION("an element that ends before its own record does")
  {
    // A record without a name has no string offset to resolve, so only the end check can reject it.
    RecMessage *msg = marshal_records(2, nullptr);

    first_element(msg)->o_next = msg->o_start;

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad element end"));
    ats_free(in);
  }
  SECTION("an element that ends past the end of the snapshot")
  {
    RecMessage *msg = marshal_records(1);

    // The read-back o_end is o_write, which is where the writer ends the last element.
    first_element(msg)->o_next = msg->o_write + INK_MIN_ALIGN;

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad element end"));
    ats_free(in);
  }
  SECTION("a next element past the end of the snapshot")
  {
    RecMessage *msg = marshal_records(2);

    // The read-back o_end is o_write, so the first element still ends inside the snapshot and only the second does not
    // fit in it.
    first_element(msg)->o_next = msg->o_write;

    RecMessage *in = write_and_read(msg, path);
    REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
    CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("element outside the snapshot"));
    ats_free(in);
  }
  SECTION("a name offset past the end of the snapshot")
  {
    RecMessage *msg = marshal_records(1);

    element_record(first_element(msg))->name = reinterpret_cast<const char *>(static_cast<intptr_t>(msg->o_end) * 2);

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad record name"));
    ats_free(in);
  }
  SECTION("a name offset inside its own record")
  {
    RecMessage *msg = marshal_records(1);

    // Byte 1 of the record is a zero byte of its record kind, so only the lower offset bound rejects this name.
    element_record(first_element(msg))->name = reinterpret_cast<const char *>(static_cast<intptr_t>(1));

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad record name"));
    ats_free(in);
  }
  SECTION("a name offset that passes the offset bound but starts past the end")
  {
    RecMessage *msg = marshal_records(1);

    // The read-back o_end is o_write, so this relative offset is in range but the name it locates is not.
    element_record(first_element(msg))->name = reinterpret_cast<const char *>(static_cast<intptr_t>(msg->o_write));

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad record name"));
    ats_free(in);
  }
  SECTION("a data type that is not a stored type")
  {
    RecMessage *msg = marshal_records(1);
    RecDataT    type{};

    SECTION("RECD_NULL")
    {
      type = RECD_NULL;
    }
    SECTION("RECD_MAX")
    {
      type = RECD_MAX;
    }
    element_record(first_element(msg))->data_type = type;

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad data type"));
    ats_free(in);
  }
  SECTION("a string value that does not resolve")
  {
    RecMessage *msg = RecMessageAlloc(RECG_NULL);
    RecRecord   rec;

    // The default string stays valid, so only the value can reject the record. Its length leaves padding after it,
    // which the unterminated case needs.
    RecRecordInit(&rec);
    rec.rec_type                = RECT_PROCESS;
    rec.data_type               = RECD_STRING;
    rec.name                    = "proxy.process.test.string";
    rec.data.rec_string         = const_cast<char *>("value");
    rec.data_default.rec_string = const_cast<char *>("dflt");
    msg                         = RecMessageMarshal_Realloc(msg, &rec);

    RecRecord *r = element_record(first_element(msg));

    SECTION("an offset past the end of the snapshot")
    {
      r->data.rec_string = reinterpret_cast<char *>(static_cast<intptr_t>(msg->o_end) * 2);
    }
    SECTION("an offset to a string that is not terminated")
    {
      char *last        = reinterpret_cast<char *>(msg) + msg->o_write - 1;
      char *default_end = reinterpret_cast<char *>(r) + reinterpret_cast<intptr_t>(r->data_default.rec_string) + sizeof("dflt");
      REQUIRE(last >= default_end);
      *last              = 'x';
      r->data.rec_string = reinterpret_cast<char *>(last - reinterpret_cast<char *>(r));
    }

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad string value"));
    ats_free(in);
  }
  SECTION("a name that is not terminated inside the snapshot")
  {
    RecMessage *msg = marshal_records(1);
    RecRecord  *r   = element_record(first_element(msg));
    // o_end still spans the whole allocation, but only the bytes up to o_write reach the file, so the name must
    // point at the last of those for the read-back offset to pass the bounds check and leave one unterminated byte.
    char *last = reinterpret_cast<char *>(msg) + msg->o_write - 1;

    *last   = 'x';
    r->name = reinterpret_cast<const char *>(last - reinterpret_cast<char *>(r));

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad record name"));
    ats_free(in);
  }

  std::filesystem::remove(path);
}

// A string that runs past its own element still ends inside the message, so only the element's end can stop the reader
// from restoring a later element's bytes as this record's name or value.
TEST_CASE("RecMessageUnmarshalNext keeps each string inside its own element", "[librecords][RecMessage]")
{
  auto          path = snap_path("ownelement");
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  SECTION("a name whose terminator is only in a later element")
  {
    RecMessage *msg   = marshal_records(2);
    auto       *first = first_element(msg);
    RecRecord  *r     = element_record(first);
    char       *name  = reinterpret_cast<char *>(r) + reinterpret_cast<intptr_t>(r->name);
    char       *end   = reinterpret_cast<char *>(msg) + first->o_next;

    // Overwrite the terminator and the padding, so the first zero byte after the name is in the second element.
    std::memset(name, 'x', end - name);

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad record name"));
    ats_free(in);
  }
  SECTION("a string value offset into a later element")
  {
    RecMessage *msg = RecMessageAlloc(RECG_NULL);
    RecRecord   rec;

    RecRecordInit(&rec);
    rec.rec_type                = RECT_PROCESS;
    rec.data_type               = RECD_STRING;
    rec.name                    = "proxy.process.test.string";
    rec.data.rec_string         = const_cast<char *>("value");
    rec.data_default.rec_string = const_cast<char *>("dflt");
    msg                         = RecMessageMarshal_Realloc(msg, &rec);

    RecRecordInit(&rec);
    rec.rec_type     = RECT_PROCESS;
    rec.data_type    = RECD_INT;
    rec.name         = "proxy.process.test.int";
    rec.data.rec_int = 1;
    msg              = RecMessageMarshal_Realloc(msg, &rec);

    auto      *first       = first_element(msg);
    RecRecord *r           = element_record(first);
    RecRecord *second      = element_record(reinterpret_cast<RecMessageEleHdr *>(reinterpret_cast<char *>(msg) + first->o_next));
    char      *second_name = reinterpret_cast<char *>(second) + reinterpret_cast<intptr_t>(second->name);

    // The second record's name is a terminated string, so only the first element's end rejects this value.
    r->data.rec_string = reinterpret_cast<char *>(second_name - reinterpret_cast<char *>(r));

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad string value"));
    ats_free(in);
  }

  std::filesystem::remove(path);
}

namespace
{
struct StringStat {
  const char *name;
  const char *value;
  const char *default_value;
};

// The middle element's strings fill it exactly: 26 + 4 + 2 bytes with their terminators, after a header and record
// that are already aligned. Its default value's terminator is then the last byte before the next element.
constexpr StringStat string_stats[] = {
  {"proxy.process.test.first",  "alpha",   "a"},
  {"proxy.process.test.middle", "two",     "2"},
  {"proxy.process.test.third",  "charlie", "c"},
};

RecMessage *
marshal_string_records()
{
  RecMessage *msg = RecMessageAlloc(RECG_NULL);

  for (auto const &stat : string_stats) {
    RecRecord rec;

    RecRecordInit(&rec);
    rec.rec_type                = RECT_PROCESS;
    rec.data_type               = RECD_STRING;
    rec.name                    = stat.name;
    rec.data.rec_string         = const_cast<char *>(stat.value);
    rec.data_default.rec_string = const_cast<char *>(stat.default_value);
    msg                         = RecMessageMarshal_Realloc(msg, &rec);
  }
  return msg;
}

// The element at index, found by following o_next from the first one, so call it before a test changes any o_next.
RecMessageEleHdr *
nth_element(RecMessage *msg, int index)
{
  RecMessageEleHdr *eh = first_element(msg);

  for (int i = 0; i < index; ++i) {
    eh = reinterpret_cast<RecMessageEleHdr *>(reinterpret_cast<char *>(msg) + eh->o_next);
  }
  return eh;
}

// Where a string of a record that has not been read back yet starts, from the offset the writer stored.
char *
stored_string(RecRecord *r, const char *offset)
{
  return reinterpret_cast<char *>(r) + reinterpret_cast<intptr_t>(offset);
}
} // namespace

// Every element but the last ends before the end of the message, so this walk shows that bounding each string by its
// own element's end still admits a string that ends right at it. The tests below show nothing past that end is admitted.
TEST_CASE("RecMessageUnmarshalNext restores every string of a multi-element snapshot", "[librecords][RecMessage]")
{
  auto              path   = snap_path("stringwalk");
  RecMessage       *msg    = marshal_string_records();
  RecMessageEleHdr *middle = nth_element(msg, 1);
  RecRecord        *r      = element_record(middle);
  char             *dflt   = stored_string(r, r->data_default.rec_string);

  REQUIRE(dflt + std::strlen(dflt) + 1 == reinterpret_cast<char *>(msg) + middle->o_next);

  RecMessage   *in = write_and_read(msg, path);
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  for (size_t i = 0; i < std::size(string_stats); ++i) {
    INFO("element " << i);
    REQUIRE((i == 0 ? RecMessageUnmarshalFirst(in, &itr, &got) : RecMessageUnmarshalNext(in, &itr, &got)) == REC_ERR_OKAY);
    CHECK(std::string(got->name) == string_stats[i].name);
    CHECK(std::string(got->data.rec_string) == string_stats[i].value);
    CHECK(std::string(got->data_default.rec_string) == string_stats[i].default_value);
  }

  CHECK(itr.next == in->entries);
  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
  CHECK(warnings().empty());
  ats_free(in);
  std::filesystem::remove(path);
}

// The cases above break the first element, which RecMessageUnmarshalFirst() reads. These break the middle element,
// which RecMessageUnmarshalNext() reads after accepting the one before it: its end, which bounds its strings, or its
// strings themselves, pointed into the element after it.
TEST_CASE("RecMessageUnmarshalNext keeps a later element's strings inside that element", "[librecords][RecMessage]")
{
  auto              path      = snap_path("laterelement");
  RecMessage       *msg       = marshal_string_records();
  RecMessageEleHdr *middle    = nth_element(msg, 1);
  RecRecord        *r         = element_record(middle);
  RecRecord        *third     = element_record(nth_element(msg, 2));
  char             *next_name = stored_string(third, third->name);
  std::string       why;

  SECTION("an end before its own record")
  {
    middle->o_next = reinterpret_cast<char *>(middle) - reinterpret_cast<char *>(msg);
    why            = "bad element end";
  }
  SECTION("an end past the end of the snapshot")
  {
    // The read-back o_end is o_write.
    middle->o_next = msg->o_write + INK_MIN_ALIGN;
    why            = "bad element end";
  }
  SECTION("a name whose terminator is only in the next element")
  {
    char *name = stored_string(r, r->name);

    // The middle element has no padding, so this also overwrites both string values. The first zero byte after the
    // name is then in the third element.
    std::memset(name, 'x', reinterpret_cast<char *>(msg) + middle->o_next - name);
    why = "bad record name";
  }
  SECTION("a string value offset into the next element")
  {
    r->data.rec_string = reinterpret_cast<char *>(next_name - reinterpret_cast<char *>(r));
    why                = "bad string value";
  }
  SECTION("a default value offset into the next element")
  {
    r->data_default.rec_string = reinterpret_cast<char *>(next_name - reinterpret_cast<char *>(r));
    why                        = "bad string value";
  }

  RecMessage   *in = write_and_read(msg, path);
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(std::string(got->name) == string_stats[0].name);
  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
  CHECK_THAT(only_warning(), gives_reason(why));
  ats_free(in);
  std::filesystem::remove(path);
}

// The walk stops after entries elements, so a count that is too small would end it early and drop every record after
// the last one counted. A count of zero would drop them all, and a negative one every record after the first. Each
// element here is otherwise valid.
TEST_CASE("RecMessageUnmarshalNext rejects an entry count that does not match the snapshot", "[librecords][RecMessage]")
{
  auto          path = snap_path("entries");
  RecMessage   *msg  = marshal_string_records();
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  REQUIRE(msg->entries == static_cast<int>(std::size(string_stats)));

  SECTION("one entry short")
  {
    msg->entries -= 1;

    // The first element is not the last one counted, so it is read, and the restore would already have applied it. The
    // second is the last one counted, and it ends before the snapshot does.
    RecMessage *in = write_and_read(std::exchange(msg, nullptr), path);
    REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
    CHECK(std::string(got->name) == string_stats[0].name);
    CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("entry count does not match the snapshot"));
    ats_free(in);
  }
  SECTION("one entry for several elements")
  {
    msg->entries = 1;

    RecMessage *in = write_and_read(std::exchange(msg, nullptr), path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("entry count does not match the snapshot"));
    ats_free(in);
  }
  SECTION("no entries for several elements")
  {
    msg->entries = 0;

    RecMessage *in = write_and_read(std::exchange(msg, nullptr), path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("entry count does not match the snapshot"));
    ats_free(in);
  }
  SECTION("a negative entry count")
  {
    msg->entries = -1;

    RecMessage *in = write_and_read(std::exchange(msg, nullptr), path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("entry count does not match the snapshot"));
    ats_free(in);
  }
  SECTION("one entry too many")
  {
    msg->entries += 1;

    // Every real element is read; the extra one would start where the snapshot ends.
    RecMessage *in = write_and_read(std::exchange(msg, nullptr), path);
    for (size_t i = 0; i < std::size(string_stats); ++i) {
      INFO("element " << i);
      REQUIRE((i == 0 ? RecMessageUnmarshalFirst(in, &itr, &got) : RecMessageUnmarshalNext(in, &itr, &got)) == REC_ERR_OKAY);
      CHECK(std::string(got->name) == string_stats[i].name);
    }
    CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("element outside the snapshot"));
    ats_free(in);
  }

  // Each section hands msg to write_and_read(), which frees it; a run that entered none still owns it.
  RecMessageFree(msg);
  std::filesystem::remove(path);
}

// RecSyncStatsFile() writes no snapshot when there is no persistent stat, so the writer never produces a message with no
// elements. One is still read quietly when its count says it has none.
TEST_CASE("RecMessageUnmarshalFirst reads a snapshot with no elements", "[librecords][RecMessage]")
{
  auto          path = snap_path("empty");
  RecMessageHdr hdr{};
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  hdr.o_start = sizeof(RecMessageHdr);
  hdr.o_write = hdr.o_end = sizeof(RecMessageHdr);

  SECTION("no entries")
  {
    hdr.entries = 0;
    write_snap(path, &hdr, sizeof(hdr));

    warnings().clear();
    RecMessage *in = RecMessageReadFromDisk(path.c_str());
    REQUIRE(in != nullptr);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK(warnings().empty());
    ats_free(in);
  }
  SECTION("a negative entry count")
  {
    hdr.entries = -1;
    write_snap(path, &hdr, sizeof(hdr));

    warnings().clear();
    RecMessage *in = RecMessageReadFromDisk(path.c_str());
    REQUIRE(in != nullptr);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("entry count does not match the snapshot"));
    ats_free(in);
  }

  std::filesystem::remove(path);
}

TEST_CASE("RecMessageUnmarshalNext rejects a misaligned element", "[librecords][RecMessage]")
{
  auto          path = snap_path("misaligned");
  RecMessageItr itr;
  RecRecord    *got   = nullptr;
  int           shift = 0;

  // Both shifts keep the element inside the snapshot and after the first one. Four bytes still aligns the element
  // header, so only the writer's own alignment rule rejects it.
  SECTION("by one byte")
  {
    shift = 1;
  }
  SECTION("by four bytes")
  {
    shift = 4;
  }

  // Records without names have no string offsets, so the shifted copy is a complete element on its own.
  RecMessage       *msg    = marshal_records(3, nullptr);
  RecMessageEleHdr *first  = first_element(msg);
  char             *second = reinterpret_cast<char *>(msg) + first->o_next;

  std::memmove(second + shift, second, sizeof(RecMessageEleHdr) + sizeof(RecRecord));
  first->o_next += shift;

  RecMessage *in = write_and_read(msg, path);
  REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
  CHECK_THAT(only_warning(), gives_reason("misaligned element"));
  ats_free(in);
  std::filesystem::remove(path);
}

// An assertion on the magic aborts only where ink_assert is live, as in a Debug build, so only such a build can catch one.
TEST_CASE("RecMessageUnmarshalNext rejects bad element magic without asserting", "[librecords][RecMessage]")
{
  auto          path = snap_path("magic");
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  SECTION("in the first element")
  {
    RecMessage *msg = marshal_records(1);

    first_element(msg)->magic = ~REC_MESSAGE_ELE_MAGIC;

    RecMessage *in = write_and_read(msg, path);
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad element magic"));
    ats_free(in);
  }
  SECTION("in a later element")
  {
    RecMessage *msg    = marshal_records(2);
    auto       *second = reinterpret_cast<RecMessageEleHdr *>(reinterpret_cast<char *>(msg) + first_element(msg)->o_next);

    second->magic = ~REC_MESSAGE_ELE_MAGIC;

    RecMessage *in = write_and_read(msg, path);
    REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
    CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
    CHECK_THAT(only_warning(), gives_reason("bad element magic"));
    ats_free(in);
  }

  std::filesystem::remove(path);
}

TEST_CASE("RecMessageUnmarshalNext rejects a record that is not a stat", "[librecords][RecMessage]")
{
  auto          path = snap_path("rectype");
  RecMessageItr itr;
  RecRecord    *got = nullptr;
  RecT          type{};

  SECTION("RECT_NULL")
  {
    type = RECT_NULL;
  }
  SECTION("RECT_CONFIG")
  {
    type = RECT_CONFIG;
  }
  SECTION("RECT_LOCAL")
  {
    type = RECT_LOCAL;
  }
  SECTION("RECT_HIDDEN_METRIC")
  {
    type = RECT_HIDDEN_METRIC;
  }
  SECTION("a combination of stat kinds")
  {
    type = static_cast<RecT>(RECT_PROCESS | RECT_NODE);
  }

  RecMessage *msg = marshal_records(1);

  element_record(first_element(msg))->rec_type = type;

  RecMessage *in = write_and_read(msg, path);
  CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
  CHECK_THAT(only_warning(), gives_reason("not a stat record"));
  ats_free(in);
  std::filesystem::remove(path);
}

namespace
{
// Write the raw bytes, since storing a value outside the enum's range through the enum type is itself undefined.
template <typename Enum>
void
store_raw(Enum *field, std::underlying_type_t<Enum> value)
{
  std::memcpy(field, &value, sizeof(value));
}
} // namespace

// A value past an enum's range of values makes even loading the field undefined, which only a build with
// -fsanitize=enum reports; the reader must reject it from the integer alone. A value just past the last enumerator is
// inside the range and is rejected by the value checks.
TEST_CASE("RecMessageUnmarshalNext rejects a type field outside its enum", "[librecords][RecMessage]")
{
  auto          path = snap_path("enumrange");
  RecMessageItr itr;
  RecRecord    *got = nullptr;
  RecMessage   *msg = marshal_records(1);
  RecRecord    *r   = element_record(first_element(msg));
  const char   *why = "not a stat record";

  SECTION("record kind just past the last enumerator")
  {
    store_raw(&r->rec_type, RECT_HIDDEN_METRIC + 1);
  }
  SECTION("record kind just past the range of RecT")
  {
    store_raw(&r->rec_type, 0x80);
  }
  SECTION("record kind of the largest int")
  {
    store_raw(&r->rec_type, 0x7fffffff);
  }
  SECTION("data type just past the last enumerator")
  {
    store_raw(&r->data_type, RECD_MAX + 1);
    why = "bad data type";
  }
  SECTION("data type just past the range of RecDataT")
  {
    store_raw(&r->data_type, 0x8);
    why = "bad data type";
  }
  SECTION("data type of the largest int")
  {
    store_raw(&r->data_type, 0x7fffffff);
    why = "bad data type";
  }

  RecMessage *in = write_and_read(msg, path);
  CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
  CHECK_THAT(only_warning(), gives_reason(why));
  ats_free(in);
  std::filesystem::remove(path);
}

TEST_CASE("RecMessageUnmarshalNext accepts every stat kind the writer emits", "[librecords][RecMessage]")
{
  auto        path = snap_path("statkinds");
  RecMessage *msg  = RecMessageAlloc(RECG_NULL);
  RecRecord   rec;

  RecRecordInit(&rec);
  rec.rec_type         = RECT_PROCESS;
  rec.data_type        = RECD_COUNTER;
  rec.name             = "proxy.process.test.counter";
  rec.data.rec_counter = 5;
  msg                  = RecMessageMarshal_Realloc(msg, &rec);

  RecRecordInit(&rec);
  rec.rec_type     = RECT_NODE;
  rec.data_type    = RECD_INT;
  rec.name         = "proxy.node.test.int";
  rec.data.rec_int = 3;
  msg              = RecMessageMarshal_Realloc(msg, &rec);

  // A raw stat may be registered with a string value, so the writer can emit one.
  RecRecordInit(&rec);
  rec.rec_type                = RECT_PLUGIN;
  rec.data_type               = RECD_STRING;
  rec.name                    = "plugin.test.string";
  rec.data.rec_string         = const_cast<char *>("value");
  rec.data_default.rec_string = const_cast<char *>("default");
  msg                         = RecMessageMarshal_Realloc(msg, &rec);

  RecMessage   *in = write_and_read(msg, path);
  RecMessageItr itr;
  RecRecord    *got = nullptr;

  REQUIRE(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(got->rec_type == RECT_PROCESS);
  CHECK(std::string(got->name) == "proxy.process.test.counter");
  CHECK(got->data.rec_counter == 5);

  REQUIRE(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(got->rec_type == RECT_NODE);
  CHECK(std::string(got->name) == "proxy.node.test.int");
  CHECK(got->data.rec_int == 3);

  REQUIRE(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_OKAY);
  CHECK(got->rec_type == RECT_PLUGIN);
  CHECK(std::string(got->name) == "plugin.test.string");
  CHECK(std::string(got->data.rec_string) == "value");
  CHECK(std::string(got->data_default.rec_string) == "default");

  CHECK(RecMessageUnmarshalNext(in, &itr, &got) == REC_ERR_FAIL);
  CHECK(warnings().empty());
  ats_free(in);
  std::filesystem::remove(path);
}

namespace
{
// Takes the records Diags away, as traffic_layout runs, and puts it back even when a check fails.
struct WithoutRecordsDiags {
  WithoutRecordsDiags() { RecSetDiags(nullptr); }
  ~WithoutRecordsDiags() { RecSetDiags(diags()); }
  WithoutRecordsDiags(const WithoutRecordsDiags &)            = delete;
  WithoutRecordsDiags &operator=(const WithoutRecordsDiags &) = delete;
};
} // namespace

// traffic_layout reads the snapshot without any Diags, so a warning written through the global Diags dereferences null
// there. Here the global Diags still catches messages and only the records Diags is gone, so a rejection that logs
// anything at all has gone through the global one.
TEST_CASE("RecMessage logs a rejected snapshot only through the records Diags", "[librecords][RecMessage]")
{
  SECTION("a header that does not match the file")
  {
    RecMessageHdr hdr{};
    auto          path = snap_path("nodiags-header");

    hdr.o_start = sizeof(RecMessageHdr);
    hdr.o_write = hdr.o_end = hdr.o_start + 4096;
    write_snap(path, &hdr, sizeof(hdr));

    WithoutRecordsDiags guard;
    warnings().clear();
    CHECK(RecMessageReadFromDisk(path.c_str()) == nullptr);
    CHECK(warnings().empty());
    std::filesystem::remove(path);
  }
  SECTION("an element that is not a stat")
  {
    auto          path = snap_path("nodiags-element");
    RecMessage   *msg  = marshal_records(1);
    RecMessageItr itr;
    RecRecord    *got = nullptr;

    element_record(first_element(msg))->rec_type = RECT_CONFIG;

    RecMessage *in = write_and_read(msg, path);

    WithoutRecordsDiags guard;
    CHECK(RecMessageUnmarshalFirst(in, &itr, &got) == REC_ERR_FAIL);
    CHECK(warnings().empty());
    ats_free(in);
    std::filesystem::remove(path);
  }
}
