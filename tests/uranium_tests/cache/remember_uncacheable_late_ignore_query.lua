--  Licensed to the Apache Software Foundation (ASF) under one
--  or more contributor license agreements.  See the NOTICE file
--  distributed with this work for additional information
--  regarding copyright ownership.  The ASF licenses this file
--  to you under the Apache License, Version 2.0 (the
--  "License"); you may not use this file except in compliance
--  with the License.  You may obtain a copy of the License at
--
--      http://www.apache.org/licenses/LICENSE-2.0
--
--  Unless required by applicable law or agreed to in writing, software
--  distributed under the License is distributed on an "AS IS" BASIS,
--  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
--  See the License for the specific language governing permissions and
--  limitations under the License.

-- Turns on cache.ignore_query for this transaction once the origin's response
-- headers arrive, when the response carries X-Ignore-Query.
function read_response()
  if ts.server_response.header['X-Ignore-Query'] then
    ts.http.config_int_set(TS_LUA_CONFIG_HTTP_CACHE_IGNORE_QUERY, 1)
    ts.debug('cache.ignore_query is now ' .. ts.http.config_int_get(TS_LUA_CONFIG_HTTP_CACHE_IGNORE_QUERY))
  end
  return 0
end

function do_remap()
  ts.hook(TS_LUA_HOOK_READ_RESPONSE_HDR, read_response)
  return 0
end
