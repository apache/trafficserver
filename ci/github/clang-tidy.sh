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

# Runs clang-tidy with the CI configuration over src/ and plugins/. The full
# log and the exported fixes go to output/clang-tidy, and the diagnostics are
# printed at the end so they are not buried in the log. Exits with
# run-clang-tidy's status. Run from the top of the source tree.

set -euxo pipefail

src_top=$(pwd)
report_dir="${src_top}/output/clang-tidy"
mkdir -p "${report_dir}"

bash ci/github/configure-analysis.sh

# The console copy drops the per-translation-unit "N warning(s) generated."
# lines, which outnumber the diagnostics by two orders of magnitude.
set +e
run-clang-tidy \
  -j "$(nproc)" \
  -quiet \
  -p build \
  -config-file=.clang-tidy-ci \
  -header-filter="^${src_top}/(include|src|plugins)/" \
  -export-fixes "${report_dir}/clang-tidy-fixes.yaml" \
  "${src_top}/(src|plugins)/.*" 2>&1 |
  tee "${report_dir}/clang-tidy.log" |
  grep -v -E "^[0-9]+ warnings? generated"
tidy_status=${PIPESTATUS[0]}
set -e

grep -h -E ":[0-9]+:[0-9]+: (fatal error|error|warning):" "${report_dir}/clang-tidy.log" |
  sed -e "s|${src_top}/||g" |
  sort -u >"${report_dir}/clang-tidy-diagnostics.txt" || true

set +x
if [ -s "${report_dir}/clang-tidy-diagnostics.txt" ]; then
  echo "clang-tidy diagnostics:"
  cat "${report_dir}/clang-tidy-diagnostics.txt"
elif [ "${tidy_status}" -ne 0 ]; then
  # A failure without a recognizable diagnostic means clang-tidy itself could
  # not run, so the end of the log explains why.
  tail -n 50 "${report_dir}/clang-tidy.log"
fi
exit "${tidy_status}"
