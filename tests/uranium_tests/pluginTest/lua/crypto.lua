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

-- Reports digests and HMACs of fixed inputs in response headers, so the test can compare them with known values.

local WHAT_DO_YA = 'what do ya want for nothing?'
local JEFE_HEX   = '4a656665'
local KEY_0B_HEX = string.rep('0b', 20)

function send_response()
    ts.client_response.header['X-MD5'] = ts.md5('abc')
    ts.client_response.header['X-MD5-Empty'] = ts.md5(nil)
    ts.client_response.header['X-MD5-Bin'] = ts.base64_encode(ts.md5_bin('abc'))
    ts.client_response.header['X-SHA1'] = ts.sha1('abc')
    ts.client_response.header['X-SHA1-Bin'] = ts.base64_encode(ts.sha1_bin('abc'))
    ts.client_response.header['X-SHA256'] = ts.sha256('abc')
    ts.client_response.header['X-SHA256-Bin'] = ts.base64_encode(ts.sha256_bin('abc'))
    ts.client_response.header['X-HMAC-MD5'] = ts.hmac_md5(JEFE_HEX, WHAT_DO_YA)
    ts.client_response.header['X-HMAC-SHA1'] = ts.hmac_sha1(JEFE_HEX, WHAT_DO_YA)
    -- Several keys in a row on one thread: each HMAC must use its own key, never the previous one's.
    ts.client_response.header['X-HMAC-SHA256-Jefe'] = ts.hmac_sha256(JEFE_HEX, WHAT_DO_YA)
    ts.client_response.header['X-HMAC-SHA256-0b'] = ts.hmac_sha256(KEY_0B_HEX, 'Hi There')
    ts.client_response.header['X-HMAC-SHA256-Empty'] = ts.hmac_sha256(nil, nil)
    ts.client_response.header['X-HMAC-SHA256-Jefe-Again'] = ts.hmac_sha256(JEFE_HEX, WHAT_DO_YA)
end

function do_remap()
    ts.hook(TS_LUA_HOOK_SEND_RESPONSE_HDR, send_response)
    return 0
end
