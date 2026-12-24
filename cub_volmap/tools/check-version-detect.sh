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
# check-version-detect.sh - verify _lgat release validation, verKey overflow
#                           safety, unverified fallback downgrade guard (P1-4),
#                           and v10.0 header / BelowMin untrusted handling (P1-5).
#
# Usage: sh tools/check-version-detect.sh [optional-11.5-db-dir] [--real-db <dir-or-vinf> ...]
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-verdet.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

[ -x "$BIN" ] || { echo "-> FAIL (no binary: $BIN)"; exit 1; }

SRCDB=""
REAL_DBS=""
while [ $# -gt 0 ]; do
  case "$1" in
    --real-db)
      [ $# -ge 2 ] || { echo "-> FAIL (--real-db requires a path)"; exit 1; }
      REAL_DBS="${REAL_DBS}${REAL_DBS:+
}$2"
      shift 2
      ;;
    *)
      SRCDB=$1
      shift
      ;;
  esac
done

cat > "$TMP/test_verdet.cpp" <<'EOF'
#include "core/DatabaseConfig.hpp"
#include "core/Options.hpp"
#include "storage/VolumeLayout.hpp"
#include "storage/VolumeRepository.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace cub_volmap;

#define CHECK(c)                                                                               \
  do                                                                                           \
    {                                                                                          \
      if (!(c))                                                                                \
	{                                                                                      \
	  std::fprintf (stderr, "CHECK FAILED line %d: %s\n", __LINE__, #c);                   \
	  return 1;                                                                            \
	}                                                                                      \
    }                                                                                          \
  while (0)

static void writeLgat (const std::string &path, const char *rel, bool withTail)
{
  std::vector<unsigned char> buf (512, 0);
  std::memcpy (buf.data () + 32, "CUBRID/LogActive", 16);
  std::memcpy (buf.data () + 64, rel, std::strlen (rel) + 1);
  if (withTail)
    {
      const INT16 iop = 16384, logp = 16384;
      std::memcpy (buf.data () + 64 + 20, &iop, sizeof (iop));
      std::memcpy (buf.data () + 64 + 22, &logp, sizeof (logp));
      buf[64 + 24] = 1;
    }
  FILE *fp = std::fopen (path.c_str (), "wb");
  if (fp != nullptr)
    {
      (void) std::fwrite (buf.data (), 1, buf.size (), fp);
      std::fclose (fp);
    }
}

int main (int argc, char **argv)
{
  (void) argc;
  CHECK (VolumeLayoutDetector::resolveVersion ("1.5").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("21474837.0").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("10.100").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("10.1.").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("10..1").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("10.1x").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("100.0").relation == VersionRelation::Unknown);
  CHECK (VolumeLayoutDetector::resolveVersion ("9.3.9").relation == VersionRelation::BelowMin);
  CHECK (VolumeLayoutDetector::resolveVersion ("10.0").relation == VersionRelation::BelowMin);
  CHECK (VolumeLayoutDetector::resolveVersion ("10.1").relation == VersionRelation::Exact);
  CHECK (VolumeLayoutDetector::resolveVersion ("11.5.0").relation == VersionRelation::Exact);
  CHECK (VolumeLayoutDetector::resolveVersion ("12.0").relation == VersionRelation::AboveMax);
  std::printf ("  ok  resolveVersion strict bounds & overflow rejection verified\n");

  const std::string dir = argv[1];
  writeLgat (dir + "/lg_15", "1.5", false);
  CHECK (!DatabaseConfig::readActiveLogHeaderFromPath (dir + "/lg_15").found);

  writeLgat (dir + "/lg_ovf", "21474837.0", false);
  CHECK (!DatabaseConfig::readActiveLogHeaderFromPath (dir + "/lg_ovf").found);

  writeLgat (dir + "/lg_fb", "10.0", false);
  const LogHeaderInfo fb = DatabaseConfig::readActiveLogHeaderFromPath (dir + "/lg_fb");
  CHECK (fb.found && !fb.verified && fb.release == "10.0");

  writeLgat (dir + "/lg_ok", "11.5.0", true);
  const LogHeaderInfo ok = DatabaseConfig::readActiveLogHeaderFromPath (dir + "/lg_ok");
  CHECK (ok.found && ok.verified && ok.release == "11.5.0" && ok.shutdownState == 1);
  std::printf ("  ok  readActiveLogHeaderFromPath verified flag & release validation verified\n");

  for (int i = 2; i < argc; i++)
    {
      Options ropts;
      ropts.dbArg = argv[i];
      VolumeRepository rvols;
      CHECK (rvols.resolveAndOpen (ropts));
      CHECK (rvols.count () > 0);
      const LogHeaderInfo &lg = rvols.logInfo ();
      CHECK (lg.found && lg.verified && !lg.release.empty ());
      CHECK (!rvols.hasUnsupportedVersion ());
      int maj = 0, min = 0;
      CHECK (std::sscanf (lg.release.c_str (), "%d.%d", &maj, &min) == 2);
      const int ver = maj * 100 + min;
      const VolumeLayout want = (ver == 1001) ? VolumeLayout::V101
				: (ver >= 1002 && ver <= 1103) ? VolumeLayout::Pre114
							       : VolumeLayout::V114Plus;
      CHECK (rvols.layout () == want);
      for (int vi = 0; vi < rvols.count (); vi++)
	{
	  const Volume &v = rvols.at (vi);
	  CHECK (!v.isPurposeUnknown ());
	  CHECK (!v.stabOutOfRange ());
	}
      std::printf ("  ok  real DB repo %s: release=%s layout=%s vols=%d purpose/stab trusted\n",
		   argv[i], lg.release.c_str (), VolumeLayoutDetector::layoutName (rvols.layout ()), rvols.count ());
    }
  return 0;
}
EOF

eval "$(sh "$ROOT/tools/build_standalone.sh" --print-env)"
(
  eval "set -- $VOLMAP_CXXFLAGS_Q $VOLMAP_INC_Q"
  "$VOLMAP_CXX" "$@" \
    "$TMP/test_verdet.cpp" \
    "$ROOT"/src/core/*.cpp "$ROOT"/src/storage/*.cpp "$ROOT"/src/monitor/DiskIoMonitor.cpp \
    -lpthread -o "$TMP/test_verdet"
)

# Pass any --real-db paths into test_verdet (read-only).
set --
if [ -n "$REAL_DBS" ]; then
  OLD_IFS=$IFS
  IFS='
'
  for rdb in $REAL_DBS; do
    set -- "$@" "$rdb"
  done
  IFS=$OLD_IFS
fi
"$TMP/test_verdet" "$TMP" "$@"

# Also verify CLI JSON output for each --real-db path.
if [ -n "$REAL_DBS" ]; then
  OLD_IFS=$IFS
  IFS='
'
  for rdb in $REAL_DBS; do
    target="$rdb"
    if [ -d "$rdb" ]; then
      target=$(find "$rdb" -maxdepth 1 -name '*_vinf' | head -n 1)
    fi
    "$BIN" --format=json "$target" > "$TMP/real.json"
    python3 - "$target" "$TMP/real.json" <<'PY'
import json, sys
target, path = sys.argv[1], sys.argv[2]
d = json.load(open(path))
assert d.get("release"), f"{target}: empty release"
notes = [n.get("note") for n in d.get("notes", [])]
assert "unsupported_volume_version" not in notes, f"{target}: unexpected unsupported_volume_version in {notes}"
vols = d.get("volumes", [])
assert vols, f"{target}: no volumes"
for v in vols:
    assert v.get("purpose") in ("permanent", "temporary"), f"{target}: bad purpose {v.get('purpose')}"
    assert v.get("stab_trusted") is True, f"{target}: expected stab_trusted=True"
    assert v.get("sectors_total", 0) > 0, f"{target}: bad sectors_total"
    assert v.get("sectors_reserved") is not None, f"{target}: unexpected null sectors_reserved"
print(f"  ok  real DB json {target}: release={d['release']} vols={len(vols)} stab_trusted=True")
PY
  done
  IFS=$OLD_IFS
fi

# End-to-end CLI check: valid 11.5 vol 0 + zero-filled damaged vol 9 MUST exit 2 with findings
# even when _lgat contains fallback "1.5", overflow "21474837.0", or unverified fallback "10.0".
DB="$TMP/db"
mkdir -p "$DB"
if [ -n "$SRCDB" ] && [ -d "$SRCDB" ]; then
  cp -a "$SRCDB"/* "$DB/"
  VINF=$(find "$DB" -maxdepth 1 -name '*_vinf' | head -n 1)
  DBNM=$(basename "$VINF" _vinf)
  python3 - "$VINF" "$DB" <<'PY'
import sys
p, d = sys.argv[1], sys.argv[2]
out = []
for ln in open(p).read().splitlines():
    parts = ln.split()
    if len(parts) >= 2:
        out.append(f"{parts[0]} {d}/{parts[1].split('/')[-1]}")
out.append(f"9 {d}/damaged_x009")
open(p, "w").write("\n".join(out) + "\n")
PY
  dd if=/dev/zero of="$DB/damaged_x009" bs=16384 count=1 2>/dev/null
  LGAT="$DB/${DBNM}_lgat"
else
  # Synthetic minimal 11.5 vol 0
  DBNM=syn
  VINF="$DB/syn_vinf"
  LGAT="$DB/syn_lgat"
  python3 - "$DB/syn" "$DB/damaged_x009" "$VINF" <<'PY'
import struct, sys
v0, v9, vinf = sys.argv[1], sys.argv[2], sys.argv[3]
pg = bytearray(16384)
prv = 32
pg[prv:prv+13] = b"CUBRID/Volume"
struct.pack_into("<hhi", pg, prv+26, 16384, 0, 0)
struct.pack_into("<iiiiii", pg, prv+36, 0, 64, 2, 0, 0, 0)
struct.pack_into("<iii", pg, prv+56, 1, 1, 1)
nm = v0.encode() + b"\x00"
struct.pack_into("<hhhh", pg, prv+124, -1, 0, len(nm), len(nm))
pg[prv+132:prv+132+len(nm)] = nm
p1 = bytearray(16384)
struct.pack_into("<ihh", p1, 0, 1, 0, 0)
p1[prv] = 0x01
with open(v0, "wb") as f:
    f.write(pg); f.write(p1); f.truncate(2 * 64 * 16384)
open(v9, "wb").write(b"\x00" * 16384)
open(vinf, "w").write(f"0 {v0}\n9 {v9}\n")
PY
fi

run_case() {
  label=$1
  rel=$2
  with_tail=$3
  python3 - "$LGAT" "$rel" "$with_tail" <<'PY'
import struct, sys
p, rel, wt = sys.argv[1], sys.argv[2].encode(), sys.argv[3] == "1"
b = bytearray(4096)
b[32:48] = b"CUBRID/LogActive"
b[64:64+len(rel)+1] = rel + b"\x00"
if wt:
    struct.pack_into("<hhB", b, 64+20, 16384, 16384, 1)
open(p, "wb").write(b)
PY
  set +e
  "$BIN" --check --format=json "$VINF" > "$TMP/out.json" 2> "$TMP/out.err"
  rc=$?
  set -e
  python3 - "$label" "$rc" "$TMP/out.json" <<'PY'
import json, sys
label, rc, path = sys.argv[1], int(sys.argv[2]), sys.argv[3]
d = json.load(open(path))
notes = [n.get("note") for n in d.get("notes", [])]
assert rc == 2, f"{label}: expected rc=2, got {rc} (notes={notes})"
assert len(d.get("findings", [])) > 0, f"{label}: expected non-empty findings"
assert "unsupported_volume_version" not in notes, f"{label}: unexpected unsupported_volume_version note"
print(f"  ok  {label}: rc={rc} findings={len(d['findings'])} notes={notes}")
PY
}

run_case "verified 11.5.0 _lgat + damaged vol 9" "11.5.0" 1
run_case "fallback 1.5 _lgat + damaged vol 9" "1.5" 0
run_case "overflow 21474837.0 _lgat + damaged vol 9" "21474837.0" 0
run_case "unverified fallback 10.0 _lgat + damaged vol 9" "10.0" 0

# P1-5: Synthetic CUBRID 10.0 DISK_VAR_HEADER checks
DB100="$TMP/db100"
DB100_ALONE="$TMP/db100_alone"
mkdir -p "$DB100" "$DB100_ALONE"
python3 - "$DB100" "$DB100_ALONE" <<'PY'
import os, struct, sys
d, da = sys.argv[1], sys.argv[2]
v0 = os.path.join(d, "old100")
va = os.path.join(da, "old100")
lg = os.path.join(d, "old100_lgat")
vi = os.path.join(d, "old100_vinf")
pg = bytearray(16384)
prv = 32
pg[prv:prv+13] = b"CUBRID/Volume"
# v10.0 DISK_VAR_HEADER layout:
# +26 iopg=16384, +28 volid=0, +32 purpose=1 (INDEX), +36 sect_npgs=64, +40 total_sects=64
struct.pack_into("<hh", pg, prv+26, 16384, 0)
struct.pack_into("<iiiiiiiiiiii", pg, prv+32, 1, 64, 64, 10, 4, 4096, 2, 1, 1, 1, 2, 2)
struct.pack_into("<hhhh", pg, prv+124, -1, 0, 10, 10)
pg[prv+132:prv+142] = b"old100_db\x00"
for p in (v0, va):
    with open(p, "wb") as f:
        f.write(pg)
        f.truncate(64 * 64 * 16384)
lb = bytearray(4096)
lb[32:48] = b"CUBRID/LogActive"
lb[64:69] = b"10.0\x00"
struct.pack_into("<hhB", lb, 64+20, 16384, 16384, 1)
open(lg, "wb").write(lb)
open(vi, "w").write(f"0 {v0}\n-1 {lg}\n")
PY

set +e
"$BIN" --format=json "$DB100_ALONE/old100" > "$TMP/p15_a.json" 2> "$TMP/p15_a.err"
rc_a=$?
set -e
if [ "$rc_a" -eq 0 ] || ! grep -q "header self-check failed" "$TMP/p15_a.err"; then
  echo "  FAIL  P1-5a standalone v10.0 should fail header self-check (rc=$rc_a)"
  cat "$TMP/p15_a.err"
  exit 1
fi
echo "  ok  P1-5a standalone v10.0 rejected (not misclassified as V114Plus): rc=$rc_a"

set +e
"$BIN" --check --format=json "$DB100/old100_vinf" > "$TMP/p15_b.json" 2> "$TMP/p15_b.err"
rc_b=$?
set -e
python3 - "$rc_b" "$TMP/p15_b.json" <<'PY'
import json, sys
rc, path = int(sys.argv[1]), sys.argv[2]
d = json.load(open(path))
notes = [n.get("note") for n in d.get("notes", [])]
assert rc == 3, f"P1-5b expected rc=3, got {rc}"
assert d.get("findings") == [], f"P1-5b expected empty findings, got {d.get('findings')}"
assert "unsupported_volume_version" in notes, f"P1-5b missing unsupported_volume_version in {notes}"
v0 = d["volumes"][0]
assert v0["purpose"] == "unknown", f"P1-5b expected purpose='unknown', got {v0['purpose']}"
assert v0["stab_trusted"] is False, f"P1-5b expected stab_trusted=False, got {v0['stab_trusted']}"
assert v0["sectors_total"] == 64, f"P1-5b expected sectors_total=64, got {v0['sectors_total']}"
assert v0["sectors_reserved"] is None, f"P1-5b expected sectors_reserved=None, got {v0['sectors_reserved']}"
print(f"  ok  P1-5b v10.0 via vinf: rc={rc} purpose={v0['purpose']} stab_trusted={v0['stab_trusted']} sectors_total={v0['sectors_total']}")
PY

echo "-> PASS"
