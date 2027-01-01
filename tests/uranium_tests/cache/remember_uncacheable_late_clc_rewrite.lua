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

-- Rewrites the request path at the cache lookup complete hook when the request
-- carries X-Rewrite-At-Clc. On every request it also names, in an X-Clc response
-- header, the lookup status each run of that hook saw, in order, or "none" if
-- it did not run.
function status_name(status)
  if status == TS_LUA_CACHE_LOOKUP_MISS then
    return 'MISS'
  elseif status == TS_LUA_CACHE_LOOKUP_HIT_STALE then
    return 'HIT_STALE'
  elseif status == TS_LUA_CACHE_LOOKUP_HIT_FRESH then
    return 'HIT_FRESH'
  elseif status == TS_LUA_CACHE_LOOKUP_SKIPPED then
    return 'SKIPPED'
  end
  return tostring(status)
end

function cache_lookup_complete()
  local name = status_name(ts.http.get_cache_lookup_status())
  if ts.ctx['clc'] then
    ts.ctx['clc'] = ts.ctx['clc'] .. ' ' .. name
  else
    ts.ctx['clc'] = name
  end
  local path = ts.client_request.header['X-Rewrite-At-Clc']
  if path then
    ts.client_request.set_uri(path)
    ts.debug('cache lookup complete hook rewrote the request path to ' .. ts.client_request.get_uri())
  end
  return 0
end

function send_response()
  ts.client_response.header['X-Clc'] = ts.ctx['clc'] or 'none'
  return 0
end

function do_remap()
  ts.hook(TS_LUA_HOOK_CACHE_LOOKUP_COMPLETE, cache_lookup_complete)
  ts.hook(TS_LUA_HOOK_SEND_RESPONSE_HDR, send_response)
  return 0
end
