#!/bin/bash
# t39: text from outside never puts a control on the terminal (no server).
#   A a record whose every string field carries ESC sequences (CSI, OSC),
#     a BEL, a C1 CSI and a bidi override - db, library, refusal reason,
#     client strings (I, J), CS names, pool names, thread names, the log
#     device - replayed in every view, piped and on a pty: none comes out
#     raw (the summary screen's own sequences aside); the JSON stays valid
#   B a stand-in cub_server whose db argument carries an escape: the server
#     list shows it sanitized
#   C (t39_text_paths.c) thread names, client strings in memory, CS names
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOOL=${CUB_CTV_TOOL:-$HERE/../cub_ctv}
T=$(mktemp -d)
PIDS=()
cleanup() { for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "t39 FAIL: $*"; exit 1; }
CSI='%1B%5B31mCSI'; OSC='%1B%5D0%3BOSC%07'; C1='%C2%9B31mCONE'; BIDI='%E2%80%AEBIDI'
awk -v a="$CSI" -v o="$OSC" -v c="$C1" -v b="$BIDI" '
$1 == "H" { $11 = a; $12 = o; $13 = c }
$1 == "I" || $1 == "J" { $5 = a; $6 = o; $7 = c; $8 = b; $9 = a; $10 = o }
$1 == "C" { $22 = $22 a }
$1 == "G" { $6 = $6 o }
$1 == "O" { $11 = c }
$1 == "D" { $4 = b }
{ print }' "$HERE/fixtures/demodb-live.rec" > "$T/l.rec"
awk -v a="$CSI" -v o="$OSC" '$1 == "G" { $6 = $6 a } $1 == "H" { $11 = o } { print }' "$HERE/fixtures/demodb-snapshot.rec" > "$T/s.rec"
bad() { # file: raw ESC, BEL, C1 or bidi override bytes present
  LC_ALL=C grep -qP '\x1b|\x07|\xc2[\x80-\x9f]|\xe2\x80[\xaa-\xae]|\xe2\x81[\xa6-\xa9]' "$1"
}
n=0
for rec in "$T/l.rec" "$T/s.rec"; do
  for view in "" --json --detail --trans --narrow --wide "--detail LOG" --plain; do
    LANG=C timeout 20 "$TOOL" --replay "$rec" --replay-speed 0 $view > "$T/out" 2>&1; rc=$?
    [ $rc -eq 0 ] || fail "$(basename "$rec") ${view:-(scroll)}: exit $rc: $(tail -1 "$T/out")"
    bad "$T/out" && fail "$(basename "$rec") ${view:-(scroll)}: a control from the record came out: $(LC_ALL=C grep -naP '\x1b|\x07|\xc2[\x80-\x9f]|\xe2\x80[\xaa-\xae]' "$T/out" | head -1 | cat -v)"
    if [ "$view" = --json ]; then
      python3 -c 'import json,sys
for l in open(sys.argv[1], encoding="utf-8"):
    json.loads(l)' "$T/out" || fail "$(basename "$rec") --json: not valid JSON"
    fi
    n=$((n + 1))
  done
done
grep -q 'CSI' "$T/out" || true
# the summary screen on a pty: its own sequences only
python3 - "$TOOL" "$T/l.rec" <<'PY' || exit 1
import os, pty, fcntl, termios, struct, time, select, sys, re
for lang in ("--en", "--ko"):
    pid, fd = pty.fork()
    if pid == 0:
        os.environ.update(LANG="en_US.UTF-8", TERM="xterm")
        os.execv(sys.argv[1], ["cub_ctv", "--replay", sys.argv[2], "--replay-speed", "4", lang])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 200, 0, 0))
    buf, t = b"", time.time()
    while time.time() - t < 2.5:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                buf += os.read(fd, 1 << 16)
            except OSError:
                break
    os.kill(pid, 15)
    os.waitpid(pid, 0)
    for what, pat in (("CSI from the record", rb"\x1b\[31mCSI"), ("OSC", rb"\x1b\]"), ("BEL", rb"\x07"),
                      ("C1", rb"\xc2[\x80-\x9f]"), ("bidi", rb"\xe2\x80[\xaa-\xae]")):
        if re.search(pat, buf):
            sys.exit("t39 FAIL: summary screen %s: %s came out raw" % (lang, what))
    if b"?[31mCSI" not in buf:
        sys.exit("t39 FAIL: summary screen %s: the sanitized text is not shown" % lang)
PY
# B: a server whose argv carries an escape
printf "#include <unistd.h>\nint main (void) { pause (); return 0; }\n" > "$T/w.c"
gcc -o "$T/cub_server" "$T/w.c" || fail "build of the stand-in"
"$T/cub_server" "$(printf 'db\033[2Jx')" &
PIDS+=("$!")
for _ in $(seq 50); do [ "$(cat /proc/${PIDS[0]}/comm 2>/dev/null)" = cub_server ] && break; sleep 0.1; done
LANG=C timeout 10 "$TOOL" -l > "$T/list" 2>&1
grep -q "db?\[2Jx" "$T/list" || fail "the stand-in not listed sanitized: $(cat -v "$T/list" | head -3)"
bad "$T/list" && fail "a control from a server's argv came out: $(cat -v "$T/list" | head -3)"
# C
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_tran\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t39" "$HERE/t39_text_paths.c" "${SRCS[@]}" -lm -lpthread \
  || fail "build (C)"
LANG=C timeout 30 "$T/t39" || exit 1
echo "t39 PASS: $n replays and the summary screen (en/ko) of records with ESC, OSC, BEL, C1 and bidi in every string field show none raw; a server argv and thread names sanitized, client strings and CS names with controls refused"
