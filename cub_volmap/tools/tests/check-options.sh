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
# check-options.sh - verify strict option parsing, nonexistent -V volid detection,
#                    --warn-idle exit semantics, and JSON schema_version.
#
#   sh tools/tests/check-options.sh [db]
DIR=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$DIR/../.." && pwd)
BIN=${VOLMAP:-$ROOT/cub_volmap}
DB=${1:-lbvdb}
rc=0

[ -x "$BIN" ] || { echo "→ FAIL (no binary: $BIN)"; exit 1; }

expect_rc() {
  want=$1; shift
  desc=$1; shift
  err=$("$BIN" "$@" >/dev/null 2>&1)
  got=$?
  if [ "$got" = "$want" ]; then
    echo "  ok     $desc (exit $got)"
  else
    echo "  FAIL   $desc: got exit $got, want $want"
    rc=1
  fi
}

# 1. Invalid -V values must fail with exit 1 (never silently exit 0).
expect_rc 1 "-V abc rejected"             --warn-idle=50 -V abc "$DB"
expect_rc 1 "-V O (letter O) rejected"    --warn-idle=50 -V O "$DB"
expect_rc 1 "-V 0abc rejected"            --warn-idle=50 -V 0abc "$DB"
expect_rc 1 "-V 999 (missing volid)"      --warn-idle=50 -V 999 "$DB"
expect_rc 1 "-V 0,999 (partial missing)"  --warn-idle=50 -V 0,999 "$DB"

# 2. Invalid --warn-idle / --format / removed --no-overlay values must exit 1.
expect_rc 1 "--warn-idle=0 rejected"      --warn-idle=0 "$DB"
expect_rc 1 "--warn-idle=150 rejected"    --warn-idle=150 "$DB"
expect_rc 1 "--warn-idle=-1 rejected"     --warn-idle=-1 "$DB"
expect_rc 1 "--warn-idle=x rejected"      --warn-idle=x "$DB"
expect_rc 1 "--warn-idle=50x rejected"    --warn-idle=50x "$DB"
expect_rc 1 "--format=xml rejected"       --format=xml "$DB"
expect_rc 1 "--no-overlay removed"        --no-overlay "$DB"
expect_rc 1 "unknown option rejected"     --definitely-unknown "$DB"

# 3. Valid --warn-idle triggers exit 2 when idle >= PCT on permanent volume, 0 when below.
TMP=$(mktemp /tmp/volmap-opts.XXXXXX)
trap 'rm -f "$TMP"' EXIT
"$BIN" --format=json "$DB" >"$TMP" 2>/dev/null || { echo "→ FAIL (cannot read $DB)"; exit 1; }

read max_perm_idle schema_ver <<EOT
$(python3 - "$TMP" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
sv = d.get("schema_version", -1)
perm_idles = [v["idle_pct"] for v in d["volumes"] if v["purpose"] != "temporary" and v["sectors_reserved"] > 0]
print(int(max(perm_idles)) if perm_idles else 0, sv)
PY
)
EOT

if [ "$schema_ver" = "1" ]; then
  echo "  ok     JSON schema_version == 1"
else
  echo "  FAIL   JSON schema_version is '$schema_ver', want 1"
  rc=1
fi

if [ "$max_perm_idle" -ge 10 ]; then
  low=$((max_perm_idle - 5))
  expect_rc 2 "--warn-idle=$low triggers exit 2 (max perm idle ~${max_perm_idle}%)" --plain --warn-idle="$low" "$DB"
fi
if [ "$max_perm_idle" -lt 99 ]; then
  expect_rc 0 "--warn-idle=100 exits 0 (max perm idle ~${max_perm_idle}%)" --plain --warn-idle=100 "$DB"
fi

if [ "$rc" = 0 ]; then echo "→ PASS"; else echo "→ FAIL"; exit 1; fi
