#! /usr/bin/env bash
#
#  Simple wrapper to run clang-format on a bunch of files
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

# Update this version when a new clang-format is desired. Pinning it keeps
# updates from unexpectedly reformatting the tree. uv fetches it from the
# clang-format wheels on PyPI, which also serve the CI runners reliably.
CLANG_FORMAT_VERSION="18.1.2"
VERSION="clang-format version ${CLANG_FORMAT_VERSION}"

# Prints the path of the pinned clang-format, fetching it into the uv cache
# if needed. Callers run that binary directly because they invoke it once per
# file, and going through uv each time would be slow.
function clang_format_binary() {
  if ! command -v uv &> /dev/null; then
    echo "uv is not installed. Please install it: https://docs.astral.sh/uv/getting-started/installation/" >&2
    return 1
  fi
  uv tool run --quiet --from clang-format@${CLANG_FORMAT_VERSION} sh -c 'command -v clang-format'
}

function main() {
  set -e # exit on error

  # Check for the option to just install clang-format without running it.
  just_install=0
  if [ "$1" = "--install" ] ; then
    just_install=1
    if [ $# -ne 1 ] ; then
      echo "No other arguments should be used with --install."
      exit 2
    fi
  fi
  DIR=${@:-$(git rev-parse --show-toplevel)}

  FORMAT=${FORMAT:-$(clang_format_binary)}

  # Make sure we only run this with our exact version
  ver=$(${FORMAT} --version)
  if [ "$ver" != "$VERSION" ]; then
      echo "Wrong version of clang-format!"
      echo "Expected: \"${VERSION}\", got: \"${ver}\""
      exit 1
  fi
  [ ${just_install} -eq 1 ] && return

  # Efficiently retrieving modification timestamps in a platform
  # independent way is challenging. We use find's -newer argument, which
  # seems to be broadly supported. The following file is created and has a
  # timestamp just before running clang-format. Any file with a timestamp
  # after this we assume was modified by clang-format.
  start_time_file=$(mktemp -t clang-format-start-time.XXXXXXXXXX)
  touch ${start_time_file}

  target_files=$(find $DIR -iname \*.[ch] -o -iname \*.cc -o -iname \*.h.in -o -iname \*.hpp -o -iname \*.cript | grep -vE 'lib/(Catch2|fastlz|highway|ls-hpack|swoc|systemtap|yamlcpp)')
  for file in ${target_files}; do
    # The ink_autoconf.h and ink_autoconf.h.in files are generated files,
    # so they do not need to be re-formatted by clang-format. Doing so
    # results in make rebuilding all our files, so we skip formatting them
    # here.
    base_name=$(basename ${file})
    [ ${base_name} = 'ink_autoconf.h.in' -o ${base_name} = 'ink_autoconf.h' ] && continue

    ${FORMAT} -i $file
  done

  find ${target_files} -newer ${start_time_file}
  rm ${start_time_file}
}

if [[ "$(basename -- "$0")" == 'clang-format.sh' ]]; then
  main "$@"
else
  # The pre-commit hook sources this file for FORMAT. CMake copies the hook
  # into .git/hooks only at configure time, so copies made from older
  # checkouts also rely on this.
  FORMAT=${FORMAT:-$(clang_format_binary)}
fi
