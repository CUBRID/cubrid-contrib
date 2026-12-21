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
# smoke-test.sh - offline PR smoke test:
#   1. builds cub_volmap cleanly using only vendored headers (0 warnings),
#   2. checks --version, --help, and missing-file error handling (exit 1),
#   3. if a target database/volume file is given, runs --plain and --format=json
#      (env-free when given a file path) and verifies exit 0 + valid output.
#
# Usage:
#   sh tools/smoke-test.sh [database-name | vinf-path | volume-file]
set -u

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
TARGET=${1:-}

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-smoke.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

BIN="$TMP/cub_volmap"
BUILD_LOG="$TMP/build.log"

echo "== 1. Offline build check =="
if ! env -u SRC -u BUILD OUT="$BIN" SHOW_WARNINGS=1 sh "$ROOT/tools/build_standalone.sh" >"$BUILD_LOG" 2>&1; then
  cat "$BUILD_LOG" >&2
  echo "FAIL: offline build failed" >&2
  exit 1
fi
if grep -iE '(^| )warning:' "$BUILD_LOG" >/dev/null 2>&1; then
  cat "$BUILD_LOG" >&2
  echo "FAIL: compiler warnings emitted during offline build" >&2
  exit 1
fi
[ -x "$BIN" ] || { echo "FAIL: built binary missing" >&2; exit 1; }
echo "  ok  offline build succeeded with 0 warnings"

echo "== 2. --version and --help check =="
VER_OUT="$TMP/version.out"
if ! "$BIN" --version >"$VER_OUT" 2>"$TMP/ver.err" || [ -s "$TMP/ver.err" ]; then
  cat "$TMP/ver.err" >&2
  echo "FAIL: --version failed" >&2
  exit 1
fi
if ! grep -q "vendored" "$VER_OUT"; then
  cat "$VER_OUT" >&2
  echo "FAIL: --version did not report vendored headers" >&2
  exit 1
fi
echo "  ok  $(cat "$VER_OUT")"

if ! "$BIN" --help >"$TMP/help.out" 2>&1; then
  cat "$TMP/help.out" >&2
  echo "FAIL: --help failed" >&2
  exit 1
fi
if ! grep -q "usage:" "$TMP/help.out"; then
  echo "FAIL: --help missing usage line" >&2
  exit 1
fi
echo "  ok  --help printed usage"

echo "== 3. Missing-file error check =="
MISS_OUT="$TMP/miss.out"
MISS_ERR="$TMP/miss.err"
env -i PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}" "$BIN" --plain "$TMP/no-such-volume-file" >"$MISS_OUT" 2>"$MISS_ERR"
MISS_RC=$?
if [ "$MISS_RC" -ne 1 ] || [ ! -s "$MISS_ERR" ]; then
  cat "$MISS_ERR" >&2
  echo "FAIL: missing-file check expected exit 1 + stderr, got rc=$MISS_RC" >&2
  exit 1
fi
echo "  ok  missing file returned exit 1 with stderr error"

echo "== 4. --plain and --format=json execution check =="
if [ -z "$TARGET" ]; then
  echo "  SKIP: volume analysis checks (--plain, --format=json) were NOT run (no target given)."
  echo "  To run full analysis checks, pass a volume file, *_vinf, or database name:"
  echo "    sh tools/smoke-test.sh /path/to/<db>/<db>"
  echo "SMOKE TEST PASS (build + CLI only; analysis checks SKIPPED)"
  exit 0
fi

PLAIN_OUT="$TMP/plain.out"
PLAIN_ERR="$TMP/plain.err"
if [ -f "$TARGET" ]; then
  env -i PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}" "$BIN" --plain "$TARGET" >"$PLAIN_OUT" 2>"$PLAIN_ERR"
  RC=$?
else
  "$BIN" --plain "$TARGET" >"$PLAIN_OUT" 2>"$PLAIN_ERR"
  RC=$?
fi

if [ "$RC" -ne 0 ]; then
  cat "$PLAIN_ERR" >&2
  echo "FAIL: --plain returned exit $RC (expected 0)" >&2
  exit 1
fi
if [ -s "$PLAIN_ERR" ]; then
  cat "$PLAIN_ERR" >&2
  echo "FAIL: --plain emitted unexpected stderr lines" >&2
  exit 1
fi

COUNTS=$(grep -E "volumes [0-9]+, files [0-9]+" "$PLAIN_OUT" | head -n 1 || true)
if [ -z "$COUNTS" ]; then
  echo "FAIL: --plain output missing volume/file summary header" >&2
  exit 1
fi
NVOL=$(printf '%s' "$COUNTS" | sed -n 's/.*volumes \([0-9][0-9]*\).*/\1/p')
NFIL=$(printf '%s' "$COUNTS" | sed -n 's/.*files \([0-9][0-9]*\).*/\1/p')
if [ -z "$NVOL" ] || [ "$NVOL" -le 0 ] || [ -z "$NFIL" ] || [ "$NFIL" -le 0 ]; then
  echo "FAIL: expected volumes > 0 and files > 0, got: $COUNTS" >&2
  exit 1
fi
echo "  ok  --plain exited 0 cleanly (volumes=$NVOL, files=$NFIL)"

JSON_OUT="$TMP/out.json"
JSON_ERR="$TMP/json.err"
if [ -f "$TARGET" ]; then
  env -i PATH="${PATH:-/usr/local/bin:/usr/bin:/bin}" "$BIN" --format=json "$TARGET" >"$JSON_OUT" 2>"$JSON_ERR"
  JRC=$?
else
  "$BIN" --format=json "$TARGET" >"$JSON_OUT" 2>"$JSON_ERR"
  JRC=$?
fi
if [ "$JRC" -ne 0 ] || [ -s "$JSON_ERR" ]; then
  cat "$JSON_ERR" >&2
  echo "FAIL: --format=json returned exit $JRC" >&2
  exit 1
fi
if command -v python3 >/dev/null 2>&1; then
  if ! python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d.get("schema_version")==1 and len(d.get("volumes",[]))>0 and isinstance(d["volumes"][0].get("stab_trusted"),bool) and len(d.get("files",[]))>0' "$JSON_OUT"; then
    echo "FAIL: invalid or incomplete JSON output" >&2
    exit 1
  fi
elif ! grep -q '"schema_version": 1' "$JSON_OUT"; then
  echo "FAIL: --format=json missing schema_version 1" >&2
  exit 1
fi
echo "  ok  --format=json exited 0 with valid JSON (schema_version=1)"
echo "SMOKE TEST PASS"
