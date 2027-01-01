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

#pragma once

/** Check whether the question of a DNS response is the question of the query.

  The case of the name is ignored. A response without a question is accepted only if it reports an error other than
  NXDOMAIN, because a server that cannot parse a query may answer with the header alone.

  @param response The response, starting with the DNS header.
  @param response_len Number of bytes in @a response.
  @param query The query as it was sent, starting with the DNS header. It must have exactly one question and nothing else.
  @param query_len Number of bytes in @a query.
  @return @c true if @a response is a response to @a query.
*/
bool dns_question_matches(unsigned char const *response, int response_len, unsigned char const *query, int query_len);
