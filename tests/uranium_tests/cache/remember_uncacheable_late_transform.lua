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

-- For a request that carries X-Transform, upper-cases the response body, asks
-- to cache both the untransformed and the transformed copy, and once the
-- origin's response headers arrive, rewrites the client request's path in place
-- to the path the response names in X-Rewrite.
function upper_transform(data, eos)
  if ts.ctx['len_set'] == nil then
    local sz = ts.http.resp_transform.get_upstream_bytes()
    if sz ~= TS_LUA_INT64_MAX then
      ts.http.resp_transform.set_downstream_bytes(sz)
    end
    ts.ctx['len_set'] = true
  end
  return string.upper(data), eos
end

function read_response()
  local path = ts.server_response.header['X-Rewrite']
  if path then
    ts.client_request.set_uri(path)
    ts.debug('read response hook rewrote the request path to ' .. ts.client_request.get_uri())
  end
  return 0
end

function do_remap()
  if ts.client_request.header['X-Transform'] then
    ts.hook(TS_LUA_RESPONSE_TRANSFORM, upper_transform)
    ts.http.resp_cache_transformed(1)
    ts.http.resp_cache_untransformed(1)
    ts.hook(TS_LUA_HOOK_READ_RESPONSE_HDR, read_response)
  end
  return 0
end
