/** @file
 *
 *  How method ACLs compare a request method with the methods a rule lists.
 *
 *  @par License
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

#pragma once

#include <string_view>
#include <strings.h>

#include "HdrToken.h"
#include "HTTP.h"

/** How a method ACL rule compares a request method with the methods it lists.
 *
 * The request parser keeps the method the client spelled, since method names are case sensitive.
 * A deny rule matches every case variant of a method it lists, while an allow rule matches only the
 * listed spelling, so changing the case of a method can get it caught by a deny but never let in
 * by an allow. Every method ACL decides its matches through these functions so that the files it
 * is configured from cannot drift apart on this rule.
 */
enum class MethodCase {
  EXACT, ///< The rule allows the methods it lists.
  FOLD,  ///< The rule denies the methods it lists.
};

/** Find the well known method a rule should test the request method against.
 *
 * @param[in] wksidx The case sensitive well known string index the parser gave the request method,
 *   or -1 if it has none.
 * @param[in] method The request method text.
 * @param[in] how How the rule compares methods.
 * @return The index of the well known method counted from CONNECT, or -1 if the request method
 *   must be matched by name against the rule's nonstandard methods. A well known token that is not
 *   a method, such as "Date", is matched by name.
 */
inline int
acl_method_index(int wksidx, std::string_view method, MethodCase how)
{
  int const idx = (how == MethodCase::FOLD ? hdrtoken_tokenize(method.data(), method.size()) : wksidx) - HTTP_WKSIDX_CONNECT;

  return (0 <= idx && idx < HTTP_WKSIDX_METHODS_CNT) ? idx : -1;
}

/** Find the well known method a configured method name refers to.
 *
 * Configured names are case insensitive for well known methods, so "get" in a rule names GET. An
 * allow rule for "get" still admits only a request spelled GET.
 *
 * @param[in] name The method name from the configuration.
 * @return The index of the well known method counted from CONNECT, or -1 if @a name is a
 *   nonstandard method.
 */
inline int
acl_config_method_index(std::string_view name)
{
  return acl_method_index(-1, name, MethodCase::FOLD);
}

/** Check whether a request method is one of a rule's nonstandard methods.
 *
 * @param[in] listed A nonstandard method the rule lists.
 * @param[in] method The request method text.
 * @param[in] how How the rule compares methods.
 * @return Whether @a method names @a listed.
 */
inline bool
acl_method_name_matches(std::string_view listed, std::string_view method, MethodCase how)
{
  if (how == MethodCase::EXACT) {
    return listed == method;
  }
  return listed.size() == method.size() && 0 == strncasecmp(listed.data(), method.data(), listed.size());
}
