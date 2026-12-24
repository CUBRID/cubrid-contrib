#!/bin/sh
#
# Copyright 2016 CUBRID Corporation
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# check-build-warnings.sh - verify both dev (g++, build_standalone.sh) and
#                           release (clang++, build_release.sh) build with 0 warnings.
#
# Usage: sh tools/check-build-warnings.sh
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-warnchk.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

check_one() {
  label="$1"
  shift
  log="$TMP/$label.log"
  echo "== $label =="
  if ! "$@" >"$log" 2>&1; then
    cat "$log" >&2
    echo "check-build-warnings: $label build FAILED" >&2
    exit 1
  fi
  if grep -nE '(^|[^a-zA-Z])warning:' "$log" >/dev/null 2>&1; then
    grep -nE '(^|[^a-zA-Z])warning:' "$log" >&2
    echo "check-build-warnings: $label build emitted warnings" >&2
    exit 1
  fi
  echo "  ok  0 warnings"
}

check_one "dev-g++" env SHOW_WARNINGS=1 OUT="$TMP/cub_volmap-dev" sh "$ROOT/tools/build_standalone.sh"
check_one "release-clang++" env SHOW_WARNINGS=1 OUT="$TMP/cub_volmap-rel" sh "$ROOT/tools/build_release.sh"
echo "-> PASS"
