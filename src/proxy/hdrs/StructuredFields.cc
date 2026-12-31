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

#include "proxy/hdrs/StructuredFields.h"

#include "tscore/ParseRules.h"
#include "swoc/TextView.h"

#include <charconv>
#include <unordered_map>

namespace structured_fields
{
namespace
{
  // RFC 9651, Section 3.1.2: the characters of a key after the first.
  bool
  is_key_char(char c)
  {
    return ParseRules::is_loalpha(c) || ParseRules::is_digit(c) || c == '_' || c == '-' || c == '.' || c == '*';
  }

  bool
  is_valid_utf8(std::string_view s)
  {
    size_t i = 0;
    while (i < s.size()) {
      auto     c = static_cast<unsigned char>(s[i]);
      size_t   n;
      char32_t cp;
      if (c < 0x80) {
        ++i;
        continue;
      } else if ((c & 0xE0) == 0xC0) {
        n  = 1;
        cp = c & 0x1F;
      } else if ((c & 0xF0) == 0xE0) {
        n  = 2;
        cp = c & 0x0F;
      } else if ((c & 0xF8) == 0xF0) {
        n  = 3;
        cp = c & 0x07;
      } else {
        return false;
      }
      // A sequence needs n continuation bytes after its first byte.
      if (i + n >= s.size()) {
        return false;
      }
      for (size_t k = 1; k <= n; ++k) {
        auto cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xC0) != 0x80) {
          return false;
        }
        cp = (cp << 6) | (cc & 0x3F);
      }
      // Reject overlong forms, surrogates and values above U+10FFFF.
      if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || (cp >= 0xD800 && cp <= 0xDFFF) ||
          cp > 0x10FFFF) {
        return false;
      }
      i += n + 1;
    }
    return true;
  }

  class Parser
  {
  public:
    explicit Parser(swoc::TextView input) : _s(input) {}

    bool
    at_end() const
    {
      return _s.empty();
    }

    void
    skip_sp()
    {
      _s.ltrim(' ');
    }

    void
    skip_ows()
    {
      _s.ltrim_if(&ParseRules::is_ws);
    }

    bool
    consume(char c)
    {
      if (!_s.empty() && _s.front() == c) {
        _s.remove_prefix(1);
        return true;
      }
      return false;
    }

    // Section 4.2.3.3.
    bool
    parse_key(std::string_view &key)
    {
      if (_s.empty() || !(ParseRules::is_loalpha(_s.front()) || _s.front() == '*')) {
        return false;
      }
      key = _s.clip_prefix_of(&is_key_char);
      return true;
    }

    // Section 4.2.3.2.
    bool
    parse_parameters()
    {
      while (consume(';')) {
        skip_sp();
        std::string_view key;
        if (!parse_key(key)) {
          return false;
        }
        if (consume('=')) {
          DictionaryMember ignored;
          if (!parse_bare_item(ignored)) {
            return false;
          }
        }
      }
      return true;
    }

    // Section 4.2.1.1.
    bool
    parse_item_or_inner_list(DictionaryMember &m)
    {
      if (!_s.empty() && _s.front() == '(') {
        return parse_inner_list(m);
      }
      return parse_item(m);
    }

  private:
    // Section 4.2.3.
    bool
    parse_item(DictionaryMember &m)
    {
      return parse_bare_item(m) && parse_parameters();
    }

    // Section 4.2.1.2.
    bool
    parse_inner_list(DictionaryMember &m)
    {
      consume('(');
      m.type = Type::InnerList;
      while (true) {
        skip_sp();
        if (_s.empty()) {
          return false;
        }
        if (consume(')')) {
          return parse_parameters();
        }
        DictionaryMember item;
        if (!parse_item(item)) {
          return false;
        }
        if (_s.empty() || (_s.front() != ' ' && _s.front() != ')')) {
          return false;
        }
      }
    }

    // Section 4.2.3.1.
    bool
    parse_bare_item(DictionaryMember &m)
    {
      if (_s.empty()) {
        return false;
      }
      char c = _s.front();
      if (c == '-' || ParseRules::is_digit(c)) {
        return parse_number(m);
      } else if (c == '"') {
        return parse_string(m);
      } else if (c == '*' || ParseRules::is_alpha(c)) {
        return parse_token(m);
      } else if (c == ':') {
        return parse_byte_sequence(m);
      } else if (c == '?') {
        return parse_boolean(m);
      } else if (c == '@') {
        return parse_date(m);
      } else if (c == '%') {
        return parse_display_string(m);
      }
      return false;
    }

    // Section 4.2.4.
    bool
    parse_number(DictionaryMember &m)
    {
      bool negative = consume('-');
      if (_s.empty() || !ParseRules::is_digit(_s.front())) {
        return false;
      }
      size_t n   = 0;
      size_t dot = std::string_view::npos;
      while (n < _s.size()) {
        char c = _s[n];
        if (ParseRules::is_digit(c)) {
          ++n;
        } else if (dot == std::string_view::npos && c == '.') {
          if (n > 12) {
            return false;
          }
          dot = n;
          ++n;
        } else {
          break;
        }
        if (dot == std::string_view::npos && n > 15) {
          return false;
        }
        if (dot != std::string_view::npos && n > 16) {
          return false;
        }
      }
      std::string_view number = _s.substr(0, n);
      _s.remove_prefix(n);
      if (dot == std::string_view::npos) {
        int64_t value = 0;
        std::from_chars(number.data(), number.data() + number.size(), value);
        m.type    = Type::Integer;
        m.integer = negative ? -value : value;
        return true;
      }
      // A Decimal must end with one to three fractional digits.
      size_t fraction = number.size() - dot - 1;
      if (fraction < 1 || fraction > 3) {
        return false;
      }
      m.type = Type::Decimal;
      return true;
    }

    // Section 4.2.5.
    bool
    parse_string(DictionaryMember &m)
    {
      consume('"');
      std::string value;
      while (!_s.empty()) {
        char c = _s.front();
        _s.remove_prefix(1);
        if (c == '\\') {
          if (_s.empty() || (_s.front() != '"' && _s.front() != '\\')) {
            return false;
          }
          value.push_back(_s.front());
          _s.remove_prefix(1);
        } else if (c == '"') {
          m.type   = Type::String;
          m.string = std::move(value);
          return true;
        } else if (c < 0x20 || c > 0x7E) {
          return false;
        } else {
          value.push_back(c);
        }
      }
      return false;
    }

    // Section 4.2.6.
    bool
    parse_token(DictionaryMember &m)
    {
      // The caller checked the first character, which is also a tchar.
      _s.clip_prefix_of([](char c) { return ParseRules::is_token(c) || c == ':' || c == '/'; });
      m.type = Type::Token;
      return true;
    }

    // Section 4.2.7.
    bool
    parse_byte_sequence(DictionaryMember &m)
    {
      consume(':');
      size_t data    = _s.clip_prefix_of([](char c) { return ParseRules::is_alnum(c) || c == '+' || c == '/'; }).size();
      size_t padding = _s.clip_prefix_of([](char c) { return c == '='; }).size();
      if (!consume(':')) {
        return false;
      }
      // The content must decode as base64. Padding is optional, but if it
      // is present, it must make the length a multiple of 4. Do not check
      // the pad bits, because the RFC says that parsers SHOULD NOT do this.
      if (data % 4 == 1 || padding > 2 || (padding > 0 && (data + padding) % 4 != 0)) {
        return false;
      }
      m.type = Type::ByteSequence;
      return true;
    }

    // Section 4.2.8.
    bool
    parse_boolean(DictionaryMember &m)
    {
      consume('?');
      if (consume('1')) {
        m.boolean = true;
      } else if (consume('0')) {
        m.boolean = false;
      } else {
        return false;
      }
      m.type = Type::Boolean;
      return true;
    }

    // Section 4.2.9.
    bool
    parse_date(DictionaryMember &m)
    {
      consume('@');
      if (!parse_number(m) || m.type != Type::Integer) {
        return false;
      }
      m.type = Type::Date;
      return true;
    }

    // Section 4.2.10.
    bool
    parse_display_string(DictionaryMember &m)
    {
      consume('%');
      if (!consume('"')) {
        return false;
      }
      std::string bytes;
      while (!_s.empty()) {
        char c = _s.front();
        _s.remove_prefix(1);
        if (c < 0x20 || c > 0x7E) {
          return false;
        } else if (c == '%') {
          // The hex digits must be lowercase.
          auto is_lchex = [](char h) { return ParseRules::is_hex(h) && !ParseRules::is_upalpha(h); };
          if (_s.size() < 2 || !is_lchex(_s[0]) || !is_lchex(_s[1])) {
            return false;
          }
          unsigned value = 0;
          std::from_chars(_s.data(), _s.data() + 2, value, 16);
          bytes.push_back(static_cast<char>(value));
          _s.remove_prefix(2);
        } else if (c == '"') {
          if (!is_valid_utf8(bytes)) {
            return false;
          }
          m.type = Type::DisplayString;
          return true;
        } else {
          bytes.push_back(c);
        }
      }
      return false;
    }

    swoc::TextView _s;
  };
} // namespace

std::optional<std::vector<DictionaryMember>>
parse_dictionary(std::string_view value)
{
  // Section 4.2: remove the leading and trailing SP of the field value.
  Parser p{swoc::TextView{value}.trim(' ')};

  // Section 4.2.2.
  std::vector<DictionaryMember>                     members;
  std::unordered_map<std::string_view, std::size_t> index;
  while (!p.at_end()) {
    DictionaryMember m;
    if (!p.parse_key(m.key)) {
      return std::nullopt;
    }
    if (p.consume('=')) {
      if (!p.parse_item_or_inner_list(m)) {
        return std::nullopt;
      }
    } else {
      m.type    = Type::Boolean;
      m.boolean = true;
      if (!p.parse_parameters()) {
        return std::nullopt;
      }
    }

    // A repeated key keeps its first position and takes the last value.
    auto [it, inserted] = index.try_emplace(m.key, members.size());
    if (inserted) {
      members.push_back(std::move(m));
    } else {
      members[it->second] = std::move(m);
    }

    p.skip_ows();
    if (p.at_end()) {
      break;
    }
    if (!p.consume(',')) {
      return std::nullopt;
    }
    p.skip_ows();
    if (p.at_end()) {
      return std::nullopt;
    }
  }
  return members;
}
} // namespace structured_fields
