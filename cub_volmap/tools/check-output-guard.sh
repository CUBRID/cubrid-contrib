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
# check-output-guard.sh - verify -o refuses to overwrite/truncate/create any file
#                         belonging to the database (baseDir, separated log dir,
#                         -V excluded temp volumes in baseDir or --temp-path,
#                         symlinks, hard links, relative paths, trailing '/',
#                         parent-dir symlinks, dangling symlinks, case variants,
#                         and fail-closed directory errors), while allowing normal
#                         report outputs and /dev/null.
#
# Usage:
#   sh tools/check-output-guard.sh [db-dir]
#     Without db-dir, synthesizes a minimal standalone 11.5 DB in a temp directory.
#     With db-dir, copies that DB into a temp directory (never touches the original).
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
DBDIR=${1:-}

[ -x "$BIN" ] || { echo "check-output-guard: missing binary $BIN" >&2; exit 1; }
if [ -n "$DBDIR" ] && [ ! -d "$DBDIR" ]; then
  echo "check-output-guard: missing DB dir $DBDIR" >&2
  exit 1
fi

python3 - "$BIN" "$DBDIR" <<'PY'
import hashlib, os, re, shutil, struct, subprocess, sys, tempfile

BIN, DBDIR = sys.argv[1], sys.argv[2]
TMP = tempfile.mkdtemp(prefix='volmap-outguard-')

def sha256_size(path):
    h = hashlib.sha256()
    sz = 0
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
            sz += len(chunk)
    return (sz, h.hexdigest())

def write_synth_vol(path, volid, purpose, nsect, next_volid=-1, next_path=""):
    pgsz = 16384
    prv = 32
    p0 = bytearray(pgsz)
    magic = b"CUBRID/Volume"
    p0[prv:prv+len(magic)] = magic
    struct.pack_into("<hh", p0, prv+26, pgsz, volid)
    struct.pack_into("<i", p0, prv+32, purpose)
    struct.pack_into("<iiii", p0, prv+36, 0, 64, nsect, 0)
    struct.pack_into("<iii", p0, prv+56, 1, 1, 1)
    struct.pack_into("<iii", p0, prv+108, -1, -1, -1)
    bn = path.encode()
    nx = next_path.encode()
    struct.pack_into("<hhhh", p0, prv+124, next_volid, 0, len(bn) + 1, len(bn) + 1 + len(nx) + (1 if nx else 0))
    p0[prv+132:prv+132+len(bn)] = bn
    if nx:
        off = prv + 132 + len(bn) + 1
        p0[off:off+len(nx)] = nx
    p1 = bytearray(pgsz)
    struct.pack_into("<i", p1, 0, 1)
    struct.pack_into("<h", p1, 20, volid)
    p1[22] = 1  # PAGE_VOLBITMAP (sanity fallback)
    p1[prv] = 0x01
    with open(path, 'wb') as f:
        f.write(p0)
        f.write(p1)
        f.truncate(nsect * 64 * pgsz)

def write_synth_lgat(path, rel="11.5.0"):
    b = bytearray(4096)
    b[32:48] = b"CUBRID/LogActive"
    rb = rel.encode()
    b[64:64+len(rb)] = rb
    struct.pack_into("<hhB", b, 64+20, 16384, 16384, 1)
    with open(path, 'wb') as f:
        f.write(b)

def strip_ts(b):
    return re.sub(rb'\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}', b'TS', b)

try:
    db_dir = os.path.join(TMP, 'db')
    log_dir = os.path.join(TMP, 'logs')
    tmp_dir = os.path.join(TMP, 'tdir')
    out_dir = os.path.join(TMP, 'out')
    os.makedirs(db_dir)
    os.makedirs(log_dir)
    os.makedirs(tmp_dir)
    os.makedirs(out_dir)

    if DBDIR:
        for fn in os.listdir(DBDIR):
            sp = os.path.join(DBDIR, fn)
            if os.path.isfile(sp):
                shutil.copy2(sp, os.path.join(db_dir, fn))
        vinf_files = [fn for fn in os.listdir(db_dir) if fn.endswith('_vinf')]
        if not vinf_files:
            raise AssertionError(f"no *_vinf found in {DBDIR}")
        db_name = vinf_files[0][:-5]
        vinf = os.path.join(db_dir, vinf_files[0])
        vinf_txt = open(vinf, 'r').read().replace(DBDIR, db_dir)
        new_lines = []
        for ln in vinf_txt.splitlines():
            parts = ln.split()
            if len(parts) >= 2 and int(parts[0]) in (-2, -4):
                bn = os.path.basename(parts[1])
                dst = os.path.join(log_dir, bn)
                src = os.path.join(db_dir, bn)
                if os.path.exists(src):
                    shutil.move(src, dst)
                new_lines.append(f"{parts[0]:>4s} {dst}")
            else:
                new_lines.append(ln)
        open(vinf, 'w').write('\n'.join(new_lines) + '\n')
        vol0 = os.path.join(db_dir, db_name)
        vol1_cand = os.path.join(db_dir, db_name + '_x001')
        vol1 = vol1_cand if os.path.exists(vol1_cand) else vol0
        lgat = os.path.join(log_dir, db_name + '_lgat')
        lginf = os.path.join(log_dir, db_name + '_lginf')
        if not os.path.exists(lginf):
            open(lginf, 'wb').write(b'LGINF_GUARD')
    else:
        db_name = 'testdb'
        vinf = os.path.join(db_dir, f'{db_name}_vinf')
        vol0 = os.path.join(db_dir, db_name)
        vol1 = os.path.join(db_dir, f'{db_name}_x001')
        lgat = os.path.join(log_dir, f'{db_name}_lgat')
        lginf = os.path.join(log_dir, f'{db_name}_lginf')
        write_synth_vol(vol0, 0, 0, 2, 1, vol1)
        write_synth_vol(vol1, 1, 0, 2)
        write_synth_lgat(lgat)
        open(lginf, 'wb').write(b'LGINF_GUARD')
        open(vinf, 'w').write(
            f"  -5 {vinf}\n"
            f"  -4 {lginf}\n"
            f"  -2 {lgat}\n"
            f"   0 {vol0}\n"
            f"   1 {vol1}\n"
        )

    # DB-dir sibling files (for no-vinf mode) and separated log-dir siblings.
    db_lginf = os.path.join(db_dir, f'{db_name}_lginf')
    db_dwb = os.path.join(db_dir, f'{db_name}_dwb')
    db_lgar = os.path.join(db_dir, f'{db_name}_lgar000')
    log_dwb = os.path.join(log_dir, f'{db_name}_dwb')
    log_lgar = os.path.join(log_dir, f'{db_name}_lgar000')
    tvol_db = os.path.join(db_dir, f'{db_name}_t32766')
    tvol_tp = os.path.join(tmp_dir, f'{db_name}_t32765')
    keys_db = os.path.join(db_dir, f'{db_name}_keys')
    bk_db = os.path.join(db_dir, f'{db_name}_bk0v000')
    lock_vol = os.path.join(db_dir, f'{db_name}__lock')
    lock_lgat = os.path.join(log_dir, f'{db_name}_lgat__lock')

    # Configured TDE key dir and HA copy-log dir.
    tde_dir = os.path.join(TMP, 'tde_keys')
    cub_root = os.path.join(TMP, 'cub_root')
    ha_base = os.path.join(TMP, 'ha_logs')
    ha_sub = os.path.join(ha_base, f'{db_name}_node1')
    os.makedirs(tde_dir)
    os.makedirs(os.path.join(cub_root, 'conf'))
    os.makedirs(ha_sub)
    tde_keys = os.path.join(tde_dir, f'{db_name}_keys')
    ha_lgar = os.path.join(ha_sub, f'{db_name}_lgar000')
    conf_file = os.path.join(cub_root, 'conf', 'cubrid.conf')
    ha_conf_file = os.path.join(cub_root, 'conf', 'cubrid_ha.conf')
    open(conf_file, 'w').write(f"[common]\ntde_keys_file_path={tde_dir}\n")
    open(ha_conf_file, 'w').write(f"[common]\nha_copy_log_base={ha_base}\n")
    extra_env = dict(os.environ, CUBRID=cub_root, CUBRID_CONF_FILE=conf_file)

    for p, content in [
        (db_lginf, b'DB_LGINF_GUARD'),
        (db_dwb, b'DB_DWB_GUARD'),
        (db_lgar, b'DB_LGAR_GUARD'),
        (log_dwb, b'LOG_DWB_GUARD_12345'),
        (log_lgar, b'LOG_LGAR_GUARD_67890'),
        (keys_db, b'TDE_KEYS_GUARD'),
        (bk_db, b'BACKUP_VOL_GUARD'),
        (lock_vol, b'LOCK_VOL_GUARD'),
        (lock_lgat, b'LOCK_LGAT_GUARD'),
        (tde_keys, b'CONF_TDE_KEYS_GUARD'),
        (ha_lgar, b'HA_COPY_LOG_GUARD'),
    ]:
        if not os.path.exists(p):
            open(p, 'wb').write(content)
    write_synth_vol(tvol_db, 32766, 1, 2)
    write_synth_vol(tvol_tp, 32765, 1, 2)

    sym_vol = os.path.join(TMP, 'sym_vol')
    hard_vol = os.path.join(TMP, 'hard_vol')
    sym_log_dwb = os.path.join(TMP, 'sym_log_dwb')
    hard_log_lgar = os.path.join(TMP, 'hard_log_lgar')
    link_logs = os.path.join(TMP, 'link_logs')
    link_out = os.path.join(TMP, 'link_out')
    dangling_lgar = os.path.join(TMP, 'dangling_lgar')
    fake_bcb = os.path.join(TMP, 'fake.bcb')
    not_a_dir = os.path.join(TMP, 'not_a_dir')

    open(fake_bcb, 'wb').write(b'FAKE_BCB_GUARD_12345')
    open(not_a_dir, 'wb').write(b'NOT_A_DIR')
    os.symlink(vol0, sym_vol)
    os.link(vol0, hard_vol)
    os.symlink(log_dwb, sym_log_dwb)
    os.link(log_lgar, hard_log_lgar)
    os.symlink(log_dir, link_logs)
    os.symlink(out_dir, link_out)
    os.symlink(os.path.join(log_dir, f'{db_name}_lgar888'), dangling_lgar)

    protected = [vol0, vol1, vinf, lgat, lginf, db_lginf, db_dwb, db_lgar,
                 log_dwb, log_lgar, tvol_db, tvol_tp, keys_db, bk_db, lock_vol,
                 lock_lgat, tde_keys, ha_lgar, fake_bcb]
    before = {p: sha256_size(p) for p in protected}

    refuse_cases = [
        ("no-vinf direct vol0",             ['--plain', '-o', vol0, vol0], None, None),
        ("no-vinf _vinf",                   ['--plain', '-o', vinf, vol0], None, None),
        ("no-vinf _lginf",                  ['--plain', '-o', db_lginf, vol0], None, None),
        ("no-vinf _dwb",                    ['--plain', '-o', db_dwb, vol0], None, None),
        ("no-vinf _lgar000",                ['--plain', '-o', db_lgar, vol0], None, None),
        ("vinf vol1",                       ['--plain', '-o', vol1, vinf], None, None),
        ("vinf sep _lgat",                  ['--plain', '-o', lgat, vinf], None, None),
        ("vinf sep _lginf",                 ['--plain', '-o', lginf, vinf], None, None),
        ("vinf sep _dwb (P1-1)",            ['--plain', '-o', log_dwb, vinf], None, None),
        ("vinf sep _lgar000 (P1-1)",        ['--plain', '-o', log_lgar, vinf], None, None),
        ("-V 0 temp in db dir (P1-1)",      ['--plain', '-V', '0', '-o', tvol_db, vinf], None, None),
        ("-V 0 --temp-path temp (P1-1)",    ['--plain', '-V', '0', '--temp-path', tmp_dir, '-o', tvol_tp, vinf], None, None),
        ("db _keys",                        ['--plain', '-o', keys_db, vinf], None, None),
        ("db _bk0v000",                     ['--plain', '-o', bk_db, vinf], None, None),
        ("db __lock",                       ['--plain', '-o', lock_vol, vinf], None, None),
        ("sep _lgat__lock",                 ['--plain', '-o', lock_lgat, vinf], None, None),
        ("configured tde_keys_file_path",   ['--plain', '-o', tde_keys, vinf], None, extra_env),
        ("configured ha_copy_log_base",     ['--plain', '-o', ha_lgar, vinf], None, extra_env),
        ("symlink to vol0",                 ['--plain', '-o', sym_vol, vinf], None, None),
        ("hardlink to vol0",                ['--plain', '-o', hard_vol, vinf], None, None),
        ("symlink to sep _dwb",             ['--plain', '-o', sym_log_dwb, vinf], None, None),
        ("hardlink to sep _lgar000",        ['--plain', '-o', hard_log_lgar, vinf], None, None),
        ("relative path to sep _dwb",       ['--plain', '-o', f'../logs/{db_name}_dwb', vinf], db_dir, None),
        ("trailing slash on sep _dwb",      ['--plain', '-o', log_dwb + '/', vinf], None, None),
        ("parent-dir symlink existing",     ['--plain', '-o', os.path.join(link_logs, f'{db_name}_dwb'), vinf], None, None),
        ("parent-dir symlink new _lgar999", ['--plain', '-o', os.path.join(link_logs, f'{db_name}_lgar999'), vinf], None, None),
        ("dangling symlink to _lgar888",    ['--plain', '-o', dangling_lgar, vinf], None, None),
        ("case-variant new _DWB via link",  ['--plain', '-o', os.path.join(link_logs, f'{db_name.upper()}_DWB'), vinf], None, None),
        ("-B bufmap input",                 ['--plain', '-B', fake_bcb, '-o', fake_bcb, vinf], None, None),
        ("fail-closed --temp-path ENOTDIR", ['--plain', '--temp-path', not_a_dir, '-o', os.path.join(out_dir, 'should_not_exist.txt'), vinf], None, None),
    ]

    import stat as statmod
    blk_dev = None
    if os.path.isdir('/dev'):
        for cand in sorted(os.listdir('/dev')):
            if re.match(r'^(sd[a-z]+|nvme\d+n\d+|vd[a-z]+)$', cand):
                cp = os.path.join('/dev', cand)
                try:
                    if statmod.S_ISBLK(os.stat(cp).st_mode):
                        blk_dev = cp
                        break
                except OSError:
                    pass
    if blk_dev:
        refuse_cases.append((f"block device {blk_dev}", ['--plain', '-o', blk_dev, vinf], None, None))
    else:
        print("  skip block device test (no /dev/sd*|nvme*|vd* found)")

    for label, args, cwd, env in refuse_cases:
        p = subprocess.run([BIN] + args, cwd=cwd, env=env, capture_output=True, text=True)
        if p.returncode == 0:
            raise AssertionError(f"{label}: expected non-zero rc, got 0 (stderr={p.stderr!r})")
        print(f"  ok  refused: {label} (rc={p.returncode})")

    must_not_exist = [
        os.path.join(log_dir, f'{db_name}_lgar999'),
        os.path.join(log_dir, f'{db_name}_lgar888'),
        os.path.join(log_dir, f'{db_name.upper()}_DWB'),
        os.path.join(out_dir, 'should_not_exist.txt'),
    ]
    for pth in must_not_exist:
        if os.path.exists(pth):
            raise AssertionError(f"refused target was created: {pth}")
    print(f"  ok  all {len(must_not_exist)} refused non-existent targets remain absent")

    for pth, meta0 in before.items():
        meta1 = sha256_size(pth)
        if meta1 != meta0:
            raise AssertionError(f"protected file changed: {pth}: before={meta0} after={meta1}")
    print(f"  ok  all {len(protected)} protected files size and SHA-256 unchanged")

    # Narrowed unreadable-dir checks (non-root only): 0711 dir, 0700 dir, hardlink nlink>1, symlink into protected dir.
    if os.geteuid() != 0:
        baseline0 = subprocess.run([BIN, '--plain', vinf], capture_output=True)
        if baseline0.returncode != 0:
            raise AssertionError(f"baseline --plain failed: rc={baseline0.returncode}, stderr={baseline0.stderr!r}")

        # 1) Traversable, non-listable protected directory (0111 simulates another user's 0711 dir)
        any_in_log = os.path.join(log_dir, 'anyname.txt')
        log_dwb_orig = sha256_size(log_dwb)
        os.chmod(log_dir, 0o111)
        try:
            allow_0711 = os.path.join(out_dir, 'allow_0711.txt')
            p = subprocess.run([BIN, '--plain', '-o', allow_0711, vinf], capture_output=True)
            if p.returncode != 0 or strip_ts(open(allow_0711, 'rb').read()) != strip_ts(baseline0.stdout):
                raise AssertionError(f"0711 outside output failed: rc={p.returncode}, stderr={p.stderr!r}")
            if b'could not inspect protected directory' not in p.stderr or log_dir.encode() not in p.stderr:
                raise AssertionError(f"0711 outside output missing warning: stderr={p.stderr!r}")
            print("  ok  0711/0111 protected dir: outside -o allowed with stderr warning (rc=0)")

            p = subprocess.run([BIN, '--plain', '-o', any_in_log, vinf], capture_output=True, text=True)
            if p.returncode == 0 or os.path.exists(any_in_log):
                raise AssertionError(f"0711 inside output not refused: rc={p.returncode}")
            print(f"  ok  0711/0111 protected dir: inside -o anyname.txt refused (rc={p.returncode})")

            sym_0711_dir = os.path.join(link_logs, 'anyname2.txt')
            p = subprocess.run([BIN, '--plain', '-o', sym_0711_dir, vinf], capture_output=True, text=True)
            if p.returncode == 0 or os.path.exists(os.path.join(log_dir, 'anyname2.txt')):
                raise AssertionError(f"0711 parent-dir symlink not refused: rc={p.returncode}")
            print(f"  ok  0711/0111 protected dir: symlink into dir refused (rc={p.returncode})")

            p = subprocess.run([BIN, '--plain', '-o', sym_log_dwb, vinf], capture_output=True, text=True)
            if p.returncode == 0:
                raise AssertionError(f"0711 symlink to file not refused: rc={p.returncode}")
            print(f"  ok  0711/0111 protected dir: symlink to file inside refused (rc={p.returncode})")

            p = subprocess.run([BIN, '--plain', '-o', hard_log_lgar, vinf], capture_output=True, text=True)
            if p.returncode == 0:
                raise AssertionError(f"0711 hardlink not refused: rc={p.returncode}")
            print(f"  ok  0711/0111 protected dir: hardlink (nlink=2) refused (rc={p.returncode})")

            if sha256_size(log_dwb) != log_dwb_orig:
                raise AssertionError("0711 protected file modified!")
        finally:
            os.chmod(log_dir, 0o755)

        # 2) Unreadable 0700 directory (either FOREIGN_0700_DIR owned by another user or chmod 0 tmp_dir)
        foreign_0700 = os.environ.get('FOREIGN_0700_DIR', '')
        foreign_hard = os.environ.get('FOREIGN_0700_HARDLINK', '')
        foreign_sym = os.environ.get('FOREIGN_0700_SYMLINK', '')
        tdir_arg = foreign_0700 if foreign_0700 else tmp_dir
        if not foreign_0700:
            os.chmod(tmp_dir, 0)
        try:
            allow_0700 = os.path.join(out_dir, 'allow_0700.txt')
            p = subprocess.run([BIN, '--plain', '--temp-path', tdir_arg, '-o', allow_0700, vinf], capture_output=True)
            if p.returncode != 0 or strip_ts(open(allow_0700, 'rb').read()) != strip_ts(baseline0.stdout):
                raise AssertionError(f"0700 outside output failed: rc={p.returncode}, stderr={p.stderr!r}")
            if b'could not inspect protected directory' not in p.stderr or tdir_arg.encode() not in p.stderr:
                raise AssertionError(f"0700 outside output missing warning: stderr={p.stderr!r}")
            print(f"  ok  unreadable 0700 dir ({tdir_arg}): outside -o allowed with stderr warning (rc=0)")

            hl_target = foreign_hard if foreign_hard else hard_log_lgar
            p = subprocess.run([BIN, '--plain', '--temp-path', tdir_arg, '-o', hl_target, vinf], capture_output=True, text=True)
            if p.returncode == 0:
                raise AssertionError(f"0700 hardlink output not refused: rc={p.returncode}")
            print(f"  ok  unreadable 0700 dir: hardlink (nlink=2) output refused (rc={p.returncode})")

            if foreign_sym:
                p = subprocess.run([BIN, '--plain', '--temp-path', tdir_arg, '-o', foreign_sym, vinf], capture_output=True, text=True)
                if p.returncode == 0:
                    raise AssertionError(f"0700 symlink into dir not refused: rc={p.returncode}")
                print(f"  ok  unreadable 0700 dir: symlink into dir refused (rc={p.returncode})")
        finally:
            if not foreign_0700:
                os.chmod(tmp_dir, 0o755)
    else:
        print("  skip unreadable dir chmod/0711/0700 tests (running as root)")

    # Normal outputs must match --plain stdout verbatim (modulo timestamp).
    baseline = subprocess.run([BIN, '--plain', vinf], capture_output=True)
    if baseline.returncode != 0:
        raise AssertionError(f"baseline --plain failed: rc={baseline.returncode}, stderr={baseline.stderr!r}")

    rep = os.path.join(out_dir, 'report.txt')
    p = subprocess.run([BIN, '--plain', '-o', rep, vinf], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"new report failed: rc={p.returncode}, stderr={p.stderr!r}")
    data1 = open(rep, 'rb').read()
    if strip_ts(data1) != strip_ts(baseline.stdout):
        raise AssertionError("new report differs from --plain stdout")
    print(f"  ok  new report file matches --plain (rc=0, {len(data1)} bytes)")

    rep2 = os.path.join(link_out, 'report2.txt')
    p = subprocess.run([BIN, '--plain', '-o', rep2, vinf], capture_output=True, text=True)
    if p.returncode != 0 or strip_ts(open(rep2, 'rb').read()) != strip_ts(baseline.stdout):
        raise AssertionError(f"parent-dir symlink report failed: rc={p.returncode}")
    print("  ok  new report via parent-dir symlink (rc=0)")

    open(rep, 'wb').write(b'X' * (100 * 1024))
    p = subprocess.run([BIN, '--plain', '-o', rep, vinf], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"overwrite report failed: rc={p.returncode}, stderr={p.stderr!r}")
    data2 = open(rep, 'rb').read()
    if len(data2) >= 100 * 1024 or b'XXXXX' in data2 or strip_ts(data2) != strip_ts(baseline.stdout):
        raise AssertionError(f"existing report not truncated cleanly: len={len(data2)}")
    print(f"  ok  existing 100KB report truncated cleanly (rc=0, {len(data2)} bytes)")

    p = subprocess.run([BIN, '--plain', '-o', '/dev/null', vinf], capture_output=True, text=True)
    if p.returncode != 0:
        raise AssertionError(f"/dev/null failed: rc={p.returncode}, stderr={p.stderr!r}")
    print("  ok  /dev/null (rc=0)")

    p = subprocess.run([BIN, '--plain', '-o', '/dev/stdout', vinf], capture_output=True)
    if p.returncode != 0 or strip_ts(p.stdout) != strip_ts(baseline.stdout):
        raise AssertionError(f"/dev/stdout failed: rc={p.returncode}")
    print("  ok  /dev/stdout (rc=0)")

    import threading
    fifo_path = os.path.join(out_dir, 'out.fifo')
    os.mkfifo(fifo_path)
    fifo_buf = []
    def read_fifo():
        with open(fifo_path, 'rb') as f:
            fifo_buf.append(f.read())
    rt = threading.Thread(target=read_fifo)
    rt.start()
    p = subprocess.run([BIN, '--plain', '-o', fifo_path, vinf], capture_output=True)
    rt.join(timeout=5)
    if p.returncode != 0 or not fifo_buf or strip_ts(fifo_buf[0]) != strip_ts(baseline.stdout):
        raise AssertionError(f"FIFO failed: rc={p.returncode}")
    print("  ok  FIFO named pipe (rc=0)")

    print("-> PASS")
finally:
    shutil.rmtree(TMP, ignore_errors=True)
PY
