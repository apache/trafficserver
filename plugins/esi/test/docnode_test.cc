/** @file

  A brief file description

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

#include <iostream>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <string>

#include "EsiParser.h"
#include "print_funcs.h"
#include "Utils.h"

using std::cout;
using std::cerr;
using std::endl;
using std::string;
using namespace EsiLib;

void
check_node_attr(const Attribute &attr, const char *name, const char *value)
{
  int name_len  = strlen(name);
  int value_len = strlen(value);
  assert(attr.name_len == name_len);
  assert(attr.value_len == value_len);
  assert(strncmp(attr.name, name, name_len) == 0);
  assert(strncmp(attr.value, value, value_len) == 0);
}

void
checkNodeList1(const DocNodeList &node_list)
{
  DocNodeList::const_iterator list_iter = node_list.begin();
  assert(list_iter->type == DocNode::TYPE_PRE);
  assert(list_iter->data_len == 4);
  assert(strncmp(list_iter->data, "foo ", list_iter->data_len) == 0);
  ++list_iter;
  assert(list_iter->type == DocNode::TYPE_INCLUDE);
  assert(list_iter->data_len == 0);
  assert(list_iter->attr_list.size() == 1);
  check_node_attr(list_iter->attr_list.front(), "src", "blah");
  ++list_iter;
  assert(list_iter->type == DocNode::TYPE_PRE);
  assert(list_iter->data_len == 4);
  assert(strncmp(list_iter->data, " bar", list_iter->data_len) == 0);
  assert((list_iter->child_nodes).size() == 0);
}

void
checkNodeList2(const DocNodeList &node_list)
{
  assert(node_list.size() == 1);
  DocNodeList::const_iterator list_iter = node_list.begin(), list_iter2, list_iter3;
  assert(list_iter->type == DocNode::TYPE_CHOOSE);

  list_iter2 = list_iter->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_WHEN);
  assert(list_iter2->attr_list.size() == 1);
  check_node_attr(list_iter2->attr_list.front(), "test", "c1");
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_TRY);
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_ATTEMPT);
  assert(list_iter2->child_nodes.size() == 2);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "foo1");
  ++list_iter3;
  assert(list_iter3->type == DocNode::TYPE_PRE);
  assert(list_iter3->data_len == static_cast<int>(strlen("raw1")));
  assert(strncmp(list_iter3->data, "raw1", list_iter3->data_len) == 0);
  ++list_iter2;
  assert(list_iter2->type == DocNode::TYPE_EXCEPT);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "bar1");

  list_iter2 = list_iter->child_nodes.begin();
  ++list_iter2;
  assert(list_iter2->type == DocNode::TYPE_WHEN);
  assert(list_iter2->attr_list.size() == 1);
  check_node_attr(list_iter2->attr_list.front(), "test", "c2");
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_TRY);
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_ATTEMPT);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "foo2");
  ++list_iter2;
  assert(list_iter2->type == DocNode::TYPE_EXCEPT);
  assert(list_iter2->child_nodes.size() == 2);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_PRE);
  assert(list_iter3->data_len == static_cast<int>(strlen("raw2")));
  assert(strncmp(list_iter3->data, "raw2", list_iter3->data_len) == 0);
  ++list_iter3;
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "bar2");

  list_iter2 = list_iter->child_nodes.begin();
  ++list_iter2;
  ++list_iter2;
  assert(list_iter2->type == DocNode::TYPE_OTHERWISE);
  assert(list_iter2->attr_list.size() == 0);
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_TRY);
  list_iter2 = list_iter2->child_nodes.begin();
  assert(list_iter2->type == DocNode::TYPE_ATTEMPT);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "foo3");
  ++list_iter2;
  assert(list_iter2->type == DocNode::TYPE_EXCEPT);
  list_iter3 = list_iter2->child_nodes.begin();
  assert(list_iter3->type == DocNode::TYPE_INCLUDE);
  assert(list_iter3->data_len == 0);
  assert(list_iter3->attr_list.size() == 1);
  check_node_attr(list_iter3->attr_list.front(), "src", "bar3");
}

// These offsets are not int32_t-aligned, so the packed fields have to be read
// and written with memcpy rather than through a cast pointer.
static void
poke_int32(string &buf, size_t offset, int32_t value)
{
  memcpy(&buf[offset], &value, sizeof(value));
}

static int32_t
peek_int32(const string &buf, size_t offset)
{
  int32_t value = 0;
  memcpy(&value, &buf[offset], sizeof(value));
  return value;
}

// A length that runs from just after the given length field up to the last
// n_trailing int32 fields of the buffer. Every byte it covers is inside the
// buffer, so only a check against the declaring node's own extent rejects it.
// Those trailing fields are the final node's attribute count and child count,
// both zero, so a reader that only honours whole buffer bounds parses them as
// an empty remainder and accepts the document.
static int32_t
len_to_trailing_fields(const string &buf, size_t len_off, size_t n_trailing)
{
  return static_cast<int32_t>(buf.size() - (len_off + sizeof(int32_t)) - n_trailing * sizeof(int32_t));
}

static bool
unpack_fails(const string &buf)
{
  DocNodeList out;
  return out.unpack(buf) == false;
}

static string
packed_try(std::initializer_list<DocNode::TYPE> child_types)
{
  DocNodeList list;
  list.push_back(DocNode(DocNode::TYPE_TRY));
  for (DocNode::TYPE child_type : child_types) {
    list.back().child_nodes.push_back(DocNode(child_type));
  }
  return list.pack();
}

static void
test_malformed_unpack()
{
  cout << endl << "==================== Test 3: malformed unpack" << endl;
  EsiParser parser("parser_test", &Debug, &Error);
  string input_data = "foo <esi:include src=blah /> bar";
  DocNodeList node_list;
  assert(parser.completeParse(node_list, input_data) == true);
  string packed = node_list.pack();

  // Node 0 begins right after the top-level int32 element count. Its layout is
  // [version:char][node_size:int32][type:DocNode::TYPE][data_len:int32]...
  const size_t node0_off          = sizeof(int32_t);
  const size_t node0_size_off     = node0_off + sizeof(char);
  const size_t node0_data_len_off = node0_size_off + sizeof(int32_t) + sizeof(DocNode::TYPE);

  // Node 1 is the include node. Its single attribute follows its (empty) data
  // string and the attribute count.
  const size_t node0_size           = peek_int32(packed, node0_size_off);
  const size_t node1_off            = node0_off + node0_size;
  const size_t node1_size_off       = node1_off + sizeof(char);
  const size_t node1_type_off       = node1_size_off + sizeof(int32_t);
  const size_t node1_data_len_off   = node1_type_off + sizeof(DocNode::TYPE);
  const size_t node1_attr_count_off = node1_data_len_off + sizeof(int32_t) + peek_int32(packed, node1_data_len_off);
  const size_t node1_name_len_off   = node1_attr_count_off + sizeof(int32_t);
  const size_t node1_value_len_off  = node1_name_len_off + sizeof(int32_t) + peek_int32(packed, node1_name_len_off);

  // The unmodified buffer unpacks, so each rejection below is due to the poke.
  {
    DocNodeList out;
    assert(out.unpack(packed) == true);
    assert(out.size() == 3);
  }

  cout << "node_size larger than buffer is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node0_size_off, 0x7fffffff);
    assert(unpack_fails(corrupt));
  }

  cout << "negative node_size is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node0_size_off, -8);
    assert(unpack_fails(corrupt));
  }

  cout << "node_size below the smallest packable node is rejected" << endl;
  {
    // The smallest node pack() emits is the version byte plus five int32 sized
    // fields. Anything shorter cannot hold a node, however the buffer is sized.
    const int32_t min_node_size = sizeof(char) + sizeof(int32_t) + sizeof(DocNode::TYPE) + 3 * sizeof(int32_t);
    string corrupt              = packed;
    poke_int32(corrupt, node0_size_off, min_node_size - 1);
    assert(unpack_fails(corrupt));
  }

  cout << "string length within the buffer but past the node's extent is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node0_data_len_off, len_to_trailing_fields(packed, node0_data_len_off, 2));
    assert(unpack_fails(corrupt));
  }

  cout << "attribute name length within the buffer but past the node's extent is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node1_name_len_off, len_to_trailing_fields(packed, node1_name_len_off, 2));
    assert(unpack_fails(corrupt));
  }

  cout << "attribute value length within the buffer but past the node's extent is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node1_value_len_off, len_to_trailing_fields(packed, node1_value_len_off, 1));
    assert(unpack_fails(corrupt));
  }

  cout << "negative attribute value length is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node1_value_len_off, -1);
    assert(unpack_fails(corrupt));
  }

  cout << "node type outside the defined range is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node1_type_off, DocNode::TYPE_SPECIAL_INCLUDE + 1);
    assert(unpack_fails(corrupt));

    corrupt = packed;
    poke_int32(corrupt, node1_type_off, -1);
    assert(unpack_fails(corrupt));
  }

  cout << "node types with a mandatory attribute are rejected without one" << endl;
  {
    // EsiProcessor reads attr_list.front() on these types unconditionally, so a
    // packed node of one of them with no attributes must not unpack. Each blob
    // here is otherwise well formed, so nothing but the attribute check rejects
    // it.
    for (DocNode::TYPE type : {DocNode::TYPE_INCLUDE, DocNode::TYPE_WHEN, DocNode::TYPE_SPECIAL_INCLUDE}) {
      DocNodeList bare;
      bare.push_back(DocNode(type));
      assert(unpack_fails(bare.pack()));
    }

    // A type with no mandatory attribute still unpacks without any.
    DocNodeList plain;
    plain.push_back(DocNode(DocNode::TYPE_PRE, "text", 4));
    const string plain_packed = plain.pack();
    DocNodeList out;
    assert(out.unpack(plain_packed) == true);
    assert(out.front().attr_list.empty());
  }

  cout << "try node without exactly one attempt and one except child is rejected" << endl;
  {
    // EsiProcessor::_handleTry dereferences both children unconditionally, since
    // EsiParser only ever emits a try node holding exactly one of each.
    DocNodeList out;
    const string well_formed = packed_try({DocNode::TYPE_ATTEMPT, DocNode::TYPE_EXCEPT});
    assert(out.unpack(well_formed) == true);
    assert(out.front().child_nodes.size() == 2);

    assert(unpack_fails(packed_try({})));
    assert(unpack_fails(packed_try({DocNode::TYPE_ATTEMPT})));
    assert(unpack_fails(packed_try({DocNode::TYPE_EXCEPT})));
    assert(unpack_fails(packed_try({DocNode::TYPE_ATTEMPT, DocNode::TYPE_ATTEMPT, DocNode::TYPE_EXCEPT})));
    assert(unpack_fails(packed_try({DocNode::TYPE_ATTEMPT, DocNode::TYPE_EXCEPT, DocNode::TYPE_PRE})));
  }

  cout << "bytes left after the last node are rejected" << endl;
  {
    assert(unpack_fails(packed + '\0'));

    // A zero count followed by anything is the same shape: the count does not
    // describe the buffer.
    DocNodeList out;
    string empty_list(sizeof(int32_t), '\0');
    assert(out.unpack(empty_list) == true);
    assert(out.empty());
    empty_list += "junk";
    assert(out.unpack(empty_list) == false);
  }

  cout << "a rejected node does not keep the previous node's attributes" << endl;
  {
    DocNode node;
    int node_len = 0;
    assert(node.unpack(packed.data() + node1_off, packed.size() - node1_off, node_len) == true);
    assert(node.attr_list.size() == 1);

    string corrupt = packed;
    poke_int32(corrupt, node1_value_len_off, -1);
    assert(node.unpack(corrupt.data() + node1_off, corrupt.size() - node1_off, node_len) == false);
    assert(node.attr_list.empty());
  }

  cout << "child node length within the buffer but past the child's extent is rejected" << endl;
  {
    // Every child read used to be checked against the whole buffer instead of
    // its own node. Two raw text children under one parent: the first child's
    // data length is stretched to the last two fields of the second, so it stays
    // inside the parent and the buffer while crossing the child that declares it.
    DocNodeList nested;
    nested.push_back(DocNode(DocNode::TYPE_PRE, "abcd", 4));
    nested.back().child_nodes.push_back(DocNode(DocNode::TYPE_PRE, "efgh", 4));
    nested.back().child_nodes.push_back(DocNode(DocNode::TYPE_PRE, "ijkl", 4));
    string nested_packed = nested.pack();
    {
      DocNodeList out;
      assert(out.unpack(nested_packed) == true);
    }

    // The first child starts after the parent's data, attribute count and
    // child count fields.
    const size_t child0_off =
      node0_data_len_off + sizeof(int32_t) + peek_int32(nested_packed, node0_data_len_off) + sizeof(int32_t) + sizeof(int32_t);
    const size_t child0_data_len_off = child0_off + sizeof(char) + sizeof(int32_t) + sizeof(DocNode::TYPE);
    string corrupt                   = nested_packed;
    poke_int32(corrupt, child0_data_len_off, len_to_trailing_fields(nested_packed, child0_data_len_off, 2));
    assert(unpack_fails(corrupt));
  }

  cout << "string length prefix past buffer is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node0_data_len_off, 0x7fffffff);
    assert(unpack_fails(corrupt));
  }

  cout << "negative string length prefix is rejected" << endl;
  {
    string corrupt = packed;
    poke_int32(corrupt, node0_data_len_off, -100);
    assert(unpack_fails(corrupt));
  }

  cout << "negative attribute count is rejected" << endl;
  {
    // The attribute count follows the node's data string, so its offset depends
    // on the packed data length.
    const size_t node0_attr_count_off = node0_data_len_off + sizeof(int32_t) + peek_int32(packed, node0_data_len_off);
    string corrupt                    = packed;
    poke_int32(corrupt, node0_attr_count_off, -1);
    assert(unpack_fails(corrupt));
  }

  cout << "truncated node buffer is rejected" << endl;
  {
    DocNode node;
    int node_len = 0;
    // Offer one byte fewer than node 0's own declared size so the truncation
    // clips this node rather than a later one.
    int32_t node0_declared_size = peek_int32(packed, node0_size_off);
    assert(node.unpack(packed.data() + node0_off, node0_declared_size - 1, node_len) == false);
  }
}

int
main()
{
  Utils::init(&Debug, &Error);

  {
    cout << endl << "==================== Test 1" << endl;
    EsiParser parser("parser_test", &Debug, &Error);
    string input_data = "foo <esi:include src=blah /> bar";

    DocNodeList node_list;
    assert(parser.completeParse(node_list, input_data) == true);
    checkNodeList1(node_list);
    assert(node_list.size() == 3);
    string packed = node_list.pack();
    node_list.clear();

    DocNodeList node_list2;
    assert(node_list2.unpack(packed) == true);
    assert(node_list2.size() == 3);
    checkNodeList1(node_list2);

    DocNodeList node_list3;
    assert(node_list3.unpack(nullptr, 90) == false);
    assert(node_list3.unpack(packed.data(), 3) == false);
    // A negative node count is malformed input. It used to be accepted as an
    // empty list, which reported success for a buffer that could not be parsed.
    int32_t node_count = -1;
    memcpy(&packed[0], &node_count, sizeof(node_count));
    assert(node_list3.unpack(packed) == false);
    node_count = 3;
    memcpy(&packed[0], &node_count, sizeof(node_count));

    DocNodeList node_list4;
    assert(node_list4.unpack(packed) == true);
    assert(node_list4.size() == 3);
    checkNodeList1(node_list4);
  }

  {
    cout << endl << "==================== Test 2" << endl;
    EsiParser parser("parser_test", &Debug, &Error);
    string input_data("<esi:choose>"
                      "<esi:when test=c1>"
                      "<esi:try>"
                      "<esi:attempt>"
                      "<esi:include src=foo1 />"
                      "raw1"
                      "</esi:attempt>"
                      "<esi:except>"
                      "<esi:include src=bar1 />"
                      "</esi:except>"
                      "</esi:try>"
                      "</esi:when>"
                      "<esi:when test=c2>"
                      "<esi:try>"
                      "<esi:attempt>"
                      "<esi:include src=foo2 />"
                      "</esi:attempt>"
                      "<esi:except>"
                      "raw2"
                      "<esi:include src=bar2 />"
                      "</esi:except>"
                      "</esi:try>"
                      "</esi:when>"
                      "<esi:otherwise>"
                      "<esi:try>"
                      "<esi:attempt>"
                      "<esi:include src=foo3 />"
                      "</esi:attempt>"
                      "<esi:except>"
                      "<esi:include src=bar3 />"
                      "</esi:except>"
                      "</esi:try>"
                      "</esi:otherwise>"
                      "</esi:choose>");

    DocNodeList node_list;
    assert(parser.completeParse(node_list, input_data) == true);
    checkNodeList2(node_list);

    string packed = node_list.pack();
    DocNodeList node_list2;
    assert(node_list2.unpack(packed) == true);
    checkNodeList2(node_list2);

    string packed2;
    node_list.pack(packed2);
    assert(packed == packed2);
    node_list2.clear();
    assert(node_list2.unpack(packed2) == true);
    checkNodeList2(node_list2);

    string packed3("hello");
    node_list.pack(packed3, true);
    assert(packed3.size() == (packed.size() + 5));
    node_list2.clear();
    assert(node_list2.unpack(packed3) == false);
    assert(node_list2.unpack(packed3.data() + 5, packed3.size() - 5) == true);
    checkNodeList2(node_list2);
  }

  test_malformed_unpack();

  cout << "All tests passed" << endl;
  return 0;
}
