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

# Prepares build/ for clang-analyzer and clang-tidy: a compilation database
# plus the few sources that are generated at build time. Run from the top of
# the source tree.

set -euxo pipefail

# Module scanning is off because otherwise the compilation database refers to
# .modmap files that only a full build creates.
cmake -B build --preset ci-clang-analyzer -DCMAKE_CXX_SCAN_FOR_MODULES=OFF

# The full build is not needed: the compilation database is written at
# configure time, and the only generated sources are the ParseRules tables that
# src/tscore/ParseRules.cc includes.
cmake --build build --target src/tscore/ParseRulesCType src/tscore/ParseRulesCTypeToLower src/tscore/ParseRulesCTypeToUpper
