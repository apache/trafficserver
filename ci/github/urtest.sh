#!/usr/bin/env bash
#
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

# Builds ATS for the Uranium tests and runs one shard of them. Run from the
# top of the source tree inside the fedora CI image.
#
# SHARD and SHARDCNT select the zero-based shard and the shard count; the
# Uranium runner reads them directly. URTEST_WORKERS is the number of pytest
# workers. When tests fail, the sandbox is archived to
# output/urtest-sandbox.tar.gz.

set -euxo pipefail

export PATH=/opt/bin:/opt/go/bin:${PATH}
sandbox=/tmp/sandbox

# AuTest files left in the tree would silently not run.
autest_files=$(find tests -type f -name '*.test.py' -print)
if [ -n "${autest_files}" ]; then
  echo "Found unconverted AuTest files, which the Uranium runner ignores:" >&2
  printf '%s\n' "${autest_files}" >&2
  exit 1
fi

cmake -B build --preset ci-fedora-urtest -DENABLE_CCACHE=OFF -DURTEST_SANDBOX="${sandbox}"
cmake --build build
cmake --install build

cd build/tests
test_status=0
env -u ATS_URTEST_SANDBOX bash ./urtest.sh --no-run-in-container --sandbox="${sandbox}" -v -n "${URTEST_WORKERS}" ||
  test_status=$?

if [ "${test_status}" -ne 0 ] && [ -d "${sandbox}" ]; then
  mkdir -p ../../output
  # Tar cannot store sockets, and cache.db files are large and rarely useful.
  tar --exclude='*.sock' --exclude='*.socket' --exclude='*/cache.db' \
    -C "$(dirname "${sandbox}")" -czf ../../output/urtest-sandbox.tar.gz "$(basename "${sandbox}")"
fi
exit "${test_status}"
