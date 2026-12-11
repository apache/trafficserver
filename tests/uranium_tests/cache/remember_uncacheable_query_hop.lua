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

-- Turns the request into a QUERY at the cache lookup complete hook of the leg whose path the
-- X-Query-At request header names. The miss that follows the hook still prepares to write, since
-- it reads the method parsed with the request, which stays GET. On this leg the next check to read
-- the header's method is the write lock, and a QUERY without a cache key takes no lock.
function cache_lookup_complete()
  local path = ts.client_request.header['X-Query-At']
  if path and ts.client_request.get_uri() == path then
    ts.client_request.set_method('QUERY')
    ts.debug('cache lookup complete hook set the method to ' .. ts.client_request.get_method() .. ' for ' .. path)
  end
  return 0
end

function do_remap()
  ts.hook(TS_LUA_HOOK_CACHE_LOOKUP_COMPLETE, cache_lookup_complete)
  return 0
end
