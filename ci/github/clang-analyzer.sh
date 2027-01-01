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

# Runs the Clang static analyzer over ATS and writes its HTML report to
# output/clang-analyzer. Exits non-zero when the analyzer reports a bug. Run
# from the top of the source tree.

set -euxo pipefail

src_top=$(pwd)
report_dir="${src_top}/output/clang-analyzer"

bash ci/github/configure-analysis.sh

# Everything under lib/ is vendored third party code except libswoc, which
# the project maintains, so only libswoc is analyzed there.
lib_excludes=()
for lib_dir in lib/*/; do
  lib_dir="${lib_dir%/}"
  if [ "${lib_dir}" != "lib/swoc" ]; then
    lib_excludes+=(--exclude "${src_top}/${lib_dir}")
  fi
done

analyze-build \
  --cdb build/compile_commands.json \
  -v \
  --status-bugs \
  --keep-empty \
  "${lib_excludes[@]}" \
  -enable-checker alpha.unix.cstring.BufferOverlap \
  -enable-checker alpha.core.BoolAssignment \
  -enable-checker alpha.core.CastSize \
  -o "${report_dir}" \
  --html-title="clang-analyzer"
