/** @file

  A parser for HTTP Structured Field Dictionaries (RFC 9651).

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

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace structured_fields
{
/// The type of the value of a Dictionary member.
enum class Type { Integer, Decimal, String, Token, ByteSequence, Boolean, Date, DisplayString, InnerList };

/** A member of a Dictionary.
 *
 * The parser examines the parameters of a member for syntax errors, but it does not keep them.
 */
struct DictionaryMember {
  std::string_view key; ///< Refers to the parsed input.
  Type             type    = Type::Boolean;
  int64_t          integer = 0;     ///< The value of an Integer or a Date.
  bool             boolean = false; ///< The value of a Boolean.
  std::string      string;          ///< The value of a String, with the escapes removed.
};

/** Parse a field value as a Dictionary (RFC 9651, Section 4.2).
 *
 * If the field has more than one line, combine the lines with ", " before the call.
 *
 * @param value The field value.
 * @return The members in the order of their first occurrence. When a key occurs more than once, the
 *   member has the value of the last occurrence. If there is a parse error, std::nullopt.
 */
std::optional<std::vector<DictionaryMember>> parse_dictionary(std::string_view value);
} // namespace structured_fields
