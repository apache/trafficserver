/** @file

  Check that a DNS response belongs to a query.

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

#include "P_DNSQuestion.h"

#include "tscore/ParseRules.h"
#include "tscore/ink_resolver.h"

#include <cstring>

bool
dns_question_matches(unsigned char const *response, int response_len, unsigned char const *query, int query_len)
{
  // The type and the class follow the name.
  constexpr int MIN_QUERY_LEN = HFIXEDSZ + 1 + QFIXEDSZ;

  if (response_len < HFIXEDSZ || query_len < MIN_QUERY_LEN) {
    return false;
  }

  HEADER header;
  memcpy(&header, response, sizeof(header));
  if (!header.qr) {
    return false;
  }

  if (header.qdcount == 0) {
    return header.rcode != NOERROR && header.rcode != NXDOMAIN;
  }

  if (ntohs(header.qdcount) != 1 || response_len < query_len) {
    return false;
  }

  // The length bytes of the labels are less than 64, so that ignoring the case does not change them.
  int const name_end = query_len - QFIXEDSZ;
  for (int i = HFIXEDSZ; i < name_end; ++i) {
    if (ParseRules::ink_tolower(response[i]) != ParseRules::ink_tolower(query[i])) {
      return false;
    }
  }

  return memcmp(response + name_end, query + name_end, QFIXEDSZ) == 0;
}
