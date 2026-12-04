#!/bin/bash

#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.


# See https://github.com/apache/trafficserver/issues/9880
ignore_unexpecte_eof=''
if openssl s_client --help 2>&1 | grep -q ignore_unexpected_eof
then
  ignore_unexpected_eof='-ignore_unexpected_eof'
fi
printf "This is a reply" | nc -l "$1"  > test.out &
# Wait for nc to listen, or ATS's forward_route connection to it is refused. A
# probe connection would use up nc's one accept, so look for the listening
# socket. The tests resolve localhost to 127.0.0.1, so only IPv4 listeners
# count: /proc/net/tcp on Linux, BSD-style netstat on macOS. With neither, the
# client starts at once. After 50 polls, about five seconds (nearer seven with
# netstat), it starts anyway.
nc_port=$1
if [ -r /proc/net/tcp ]; then
  port=$(printf ':%04X ' "$1")
  nc_listening() { grep -q "^ *[0-9]*: [0-9A-F]*${port}[0-9A-F]*:0000 0A " /proc/net/tcp; }
elif command -v netstat > /dev/null; then
  nc_listening() {
    netstat -an -p tcp 2> /dev/null |
      awk -v p="$nc_port" '$1 ~ /^tcp4/ && $6 == "LISTEN" && $4 ~ "[.]" p "$" { f = 1 } END { exit !f }'
  }
else
  nc_listening() { true; }
fi
listening=''
for _ in $(seq 50); do
  nc_listening && listening=1 && break
  sleep 0.1
done
[ -n "$listening" ] || echo "nc is not listening on port $1" >&2
echo "This is a test" | openssl s_client -servername bar.com -connect "localhost:$2" -ign_eof ${ignore_unexpected_eof}
