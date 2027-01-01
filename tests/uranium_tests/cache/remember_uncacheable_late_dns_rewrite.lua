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

-- Rewrites the request path at the origin DNS hook, after the cache lookup
-- and before the request goes to the origin, when the request carries
-- X-Rewrite-At-Dns.
function os_dns()
  local path = ts.client_request.header['X-Rewrite-At-Dns']
  if path then
    ts.client_request.set_uri(path)
    ts.debug('origin DNS hook rewrote the request path to ' .. ts.client_request.get_uri())
  end
  return 0
end

function do_remap()
  ts.hook(TS_LUA_HOOK_OS_DNS, os_dns)
  return 0
end
