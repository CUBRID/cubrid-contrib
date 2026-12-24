#!/bin/sh
#
# check-chain-break.sh - verify no-vinf broken chain and missing vol 0 are recorded in
#                        skipped_volumes (exit 3) while keeping chain_notes, and respect -V.
#
# Usage: sh tools/tests/check-chain-break.sh [db-dir]
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
DBDIR=${1:?usage: sh tools/tests/check-chain-break.sh <dir containing lbvdb and lbvdb_x001>}

[ -x "$BIN" ] || { echo "check-chain-break: missing binary $BIN" >&2; exit 1; }
[ -f "$DBDIR/lbvdb" ] || { echo "check-chain-break: missing $DBDIR/lbvdb" >&2; exit 1; }
[ -f "$DBDIR/lbvdb_x001" ] || { echo "check-chain-break: missing $DBDIR/lbvdb_x001" >&2; exit 1; }

python3 - "$BIN" "$DBDIR" <<'PY'
import json, os, shutil, subprocess, sys, tempfile

BIN, DBDIR = sys.argv[1], sys.argv[2]
TMP = tempfile.mkdtemp(prefix='volmap-chain-')

try:
    # 1. Copy only vol 0 (missing vol 1 & no vinf) -> chain broken at vol 1
    d0 = os.path.join(TMP, 'only0')
    os.makedirs(d0)
    shutil.copy2(os.path.join(DBDIR, 'lbvdb'), os.path.join(d0, 'lbvdb'))
    v0 = os.path.join(d0, 'lbvdb')

    p = subprocess.run([BIN, '--plain', v0], capture_output=True, text=True)
    if p.returncode != 3:
        raise AssertionError(f"only0 --plain expected rc=3, got {p.returncode}\n{p.stderr}")
    if 'chain broken at vol 1' not in p.stdout or 'SKIPPED VOLUMES' not in p.stdout:
        raise AssertionError(f"only0 --plain missing chain broken / SKIPPED VOLUMES:\n{p.stdout}")
    print("  ok  only0 --plain rc=3 with chain broken + SKIPPED VOLUMES")

    p = subprocess.run([BIN, '--format=json', v0], capture_output=True, text=True)
    if p.returncode != 3:
        raise AssertionError(f"only0 json expected rc=3, got {p.returncode}\n{p.stderr}")
    d = json.loads(p.stdout)
    sv = d.get('skipped_volumes', [])
    cn = d.get('chain_notes', [])
    if len(sv) != 1 or sv[0].get('listed_volid') != 1 or sv[0].get('cause') != 'unreadable':
        raise AssertionError(f"only0 json unexpected skipped_volumes: {sv}")
    if len(cn) != 1 or 'chain broken at vol 1' not in cn[0]:
        raise AssertionError(f"only0 json unexpected chain_notes: {cn}")
    print("  ok  only0 json rc=3 with skipped_volumes=1 (vol 1, unreadable) and chain_notes=1")

    p = subprocess.run([BIN, '--plain', '-V', '0', v0], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"only0 --plain -V 0 expected rc=0, got {p.returncode}\n{p.stderr}")
    print("  ok  only0 --plain -V 0 rc=0")

    p = subprocess.run([BIN, '--format=json', '-V', '0', v0], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"only0 json -V 0 expected rc=0, got {p.returncode}\n{p.stderr}")
    d = json.loads(p.stdout)
    if len(d.get('skipped_volumes', [])) != 0:
        raise AssertionError(f"only0 json -V 0 unexpected skipped_volumes: {d.get('skipped_volumes')}")
    print("  ok  only0 json -V 0 rc=0 with skipped_volumes=0")

    # 2. Copy only vol 1 (missing vol 0 & no vinf) -> single volume (vol 0 not found)
    d1 = os.path.join(TMP, 'only1')
    os.makedirs(d1)
    shutil.copy2(os.path.join(DBDIR, 'lbvdb_x001'), os.path.join(d1, 'lbvdb_x001'))
    v1 = os.path.join(d1, 'lbvdb_x001')

    p = subprocess.run([BIN, '--format=json', v1], capture_output=True, text=True)
    if p.returncode != 3:
        raise AssertionError(f"only1 json expected rc=3, got {p.returncode}\n{p.stderr}")
    d = json.loads(p.stdout)
    sv = d.get('skipped_volumes', [])
    cn = d.get('chain_notes', [])
    if len(sv) != 1 or sv[0].get('listed_volid') != 0 or sv[0].get('cause') != 'unreadable':
        raise AssertionError(f"only1 json unexpected skipped_volumes: {sv}")
    if len(cn) != 1 or 'single volume (vol 0 not found)' not in cn[0]:
        raise AssertionError(f"only1 json unexpected chain_notes: {cn}")
    print("  ok  only1 json rc=3 with skipped_volumes=1 (vol 0, unreadable) and single volume note")

    p = subprocess.run([BIN, '--format=json', '-V', '1', v1], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"only1 json -V 1 expected rc=0, got {p.returncode}\n{p.stderr}")
    print("  ok  only1 json -V 1 rc=0")

    print("-> PASS")
finally:
    shutil.rmtree(TMP, ignore_errors=True)
PY
