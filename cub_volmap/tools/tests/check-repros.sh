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
# check-repros.sh - build & run regression reproducers tools/tests/repro_item1..4.cpp,
#                   repro_p1_6/7/8/12 + repro_p2_4_tracker (ASan), repro_p1_9_tsan (TSan),
#                   repro_skipped_reuse.cpp, repro_short_stab.cpp, repro_sys_lastpage.cpp,
#                   and repro_rescan_recovery.cpp under ASan+UBSan, Valgrind (item 1),
#                   and TSan (items 3-4, new repros).
set -e

CXX=${CXX:-g++}
SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
HDR_DIR="$ROOT/third_party/cubrid_headers"

if [ -n "${SRC:-}" ]; then
  BUILD=${BUILD:-$SRC/build_release}
  if [ ! -d "$SRC/src/storage" ] || [ ! -d "$BUILD" ]; then
    echo "SKIP/FAIL: set SRC=/path/to/cubrid-src (with built $BUILD)" >&2
    exit 1
  fi
  INC="-I$ROOT/src -I$SRC/src/executables -I$SRC/src/storage -I$SRC/src/base -I$SRC/src/compat \
 -I$SRC/src/transaction -I$SRC/src/object -I$SRC/src/parser -I$SRC/src/query \
 -I$SRC/src/connection -I$SRC/src/communication -I$SRC/src/thread -I$SRC/src/monitor \
 -I$SRC/src/session -I$SRC/src/xasl -I$SRC/src/api -I$SRC/src/sp -I$SRC/src/method \
 -I$BUILD -I$SRC/include -I$SRC/3rdparty/rapidjson/include"
else
  INC="-I$ROOT/src -I$HDR_DIR/gen -I$HDR_DIR/stub -I$HDR_DIR/include \
 -I$HDR_DIR/src/base -I$HDR_DIR/src/compat -I$HDR_DIR/src/storage \
 -I$HDR_DIR/src/thread -I$HDR_DIR/src/transaction"
fi

LIB_SRCS="
$ROOT/src/core/Options.cpp
$ROOT/src/core/FormatUtil.cpp
$ROOT/src/core/DatabaseConfig.cpp
$ROOT/src/storage/VolumeLayout.cpp
$ROOT/src/storage/FdCache.cpp
$ROOT/src/storage/Volume.cpp
$ROOT/src/storage/FileEntry.cpp
$ROOT/src/storage/FileRegistry.cpp
$ROOT/src/storage/VolumeRepository.cpp
$ROOT/src/storage/BufferPoolSnapshot.cpp
$ROOT/src/storage/FileDiscovery.cpp
$ROOT/src/storage/DeepScanner.cpp
$ROOT/src/storage/RecordInspector.cpp
$ROOT/src/monitor/ProcessMonitor.cpp
$ROOT/src/monitor/DiskIoMonitor.cpp
$ROOT/src/analysis/FragmentationAnalyzer.cpp
$ROOT/src/analysis/DiagnosticsEngine.cpp
$ROOT/src/render/CellModel.cpp
$ROOT/src/render/BatchReporter.cpp
$ROOT/src/render/JsonReporter.cpp
$ROOT/src/tui/TerminalGuard.cpp
$ROOT/src/tui/GridWindow.cpp
$ROOT/src/tui/PreviewPanel.cpp
$ROOT/src/tui/DrilldownOverlay.cpp
$ROOT/src/tui/FileListOverlay.cpp
$ROOT/src/tui/HelpPager.cpp
$ROOT/src/tui/WorkerPool.cpp
$ROOT/src/tui/InteractiveViewer.cpp
$ROOT/src/app/VolmapApp.cpp
"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-repros.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

compile_objs() {
  tag=$1
  san=$2
  out_dir="$TMP/$tag"
  mkdir -p "$out_dir/obj"
  objs=""
  pids=""
  fail=0
  jobs=${JOBS:-$(nproc 2>/dev/null || echo 4)}
  n=0
  flags="-std=gnu++17 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -DVOLMAP_STANDALONE -pthread $san"
  for f in $LIB_SRCS; do
    b=$(basename "$f" .cpp)
    obj="$out_dir/obj/$b.o"
    objs="$objs $obj"
    "$CXX" $flags $INC -c "$f" -o "$obj" >"$obj.log" 2>&1 &
    pids="$pids $!"
    n=$((n + 1))
    if [ "$n" -ge "$jobs" ]; then
      for p in $pids; do wait "$p" || fail=1; done
      pids=""; n=0
    fi
  done
  for p in $pids; do wait "$p" || fail=1; done
  for f in $LIB_SRCS; do
    b=$(basename "$f" .cpp)
    [ -s "$out_dir/obj/$b.log" ] && cat "$out_dir/obj/$b.log"
  done
  [ "$fail" -eq 0 ] || { echo "[$tag] compile failed" >&2; exit 1; }
  eval "OBJS_$tag=\"$objs\""
  eval "FLAGS_$tag=\"$flags\""
}

compile_objs asan "-fsanitize=address,undefined -fno-sanitize-recover=all"
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_string_checks=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
echo "== Repro 1..4 + skipped_reuse + short_stab + sys_lastpage + rescan_recovery (ASan + UBSan) =="
for n in 1 2 3 4; do
  "$CXX" $FLAGS_asan $INC "$SELF/repro_item$n.cpp" $OBJS_asan -o "$TMP/asan/repro$n"
  "$TMP/asan/repro$n"
done
"$CXX" $FLAGS_asan $INC "$SELF/repro_skipped_reuse.cpp" $OBJS_asan -o "$TMP/asan/repro_skipped_reuse"
"$TMP/asan/repro_skipped_reuse"
"$CXX" $FLAGS_asan $INC "$SELF/repro_short_stab.cpp" $OBJS_asan -o "$TMP/asan/repro_short_stab"
"$TMP/asan/repro_short_stab"
"$CXX" $FLAGS_asan $INC "$SELF/repro_sys_lastpage.cpp" $OBJS_asan -o "$TMP/asan/repro_sys_lastpage"
"$TMP/asan/repro_sys_lastpage"
"$CXX" $FLAGS_asan $INC "$SELF/repro_rescan_recovery.cpp" $OBJS_asan -o "$TMP/asan/repro_rescan_recovery"
"$TMP/asan/repro_rescan_recovery"
"$CXX" $FLAGS_asan $INC "$SELF/repro_p1_6.cpp" $OBJS_asan -o "$TMP/asan/repro_p1_6"
"$TMP/asan/repro_p1_6"
"$CXX" $FLAGS_asan $INC "$SELF/repro_p1_7.cpp" $OBJS_asan -o "$TMP/asan/repro_p1_7"
"$TMP/asan/repro_p1_7"
"$CXX" $FLAGS_asan $INC "$SELF/repro_p1_8.cpp" $OBJS_asan -o "$TMP/asan/repro_p1_8"
"$TMP/asan/repro_p1_8"
"$CXX" $FLAGS_asan $INC "$SELF/repro_p1_12.cpp" $OBJS_asan -o "$TMP/asan/repro_p1_12"
"$TMP/asan/repro_p1_12"
"$CXX" $FLAGS_asan $INC "$SELF/repro_p2_4_tracker.cpp" $OBJS_asan -o "$TMP/asan/repro_p2_4_tracker"
"$TMP/asan/repro_p2_4_tracker"
if [ -n "${VINF:-}" ]; then
  "$CXX" $FLAGS_asan -DCHECK_DIRTY_COPY $INC "$SELF/repro_p2_3_copy_shadow.cpp" $OBJS_asan -o "$TMP/asan/repro_p2_3_copy_shadow"
  "$TMP/asan/repro_p2_3_copy_shadow" "$VINF"
else
  echo "  skip repro_p2_3_copy_shadow (set VINF=<db_vinf> to run)"
fi

if command -v valgrind >/dev/null 2>&1; then
  compile_objs vg ""
  echo "== Repro 1 (Valgrind --track-origins=yes) =="
  "$CXX" $FLAGS_vg $INC "$SELF/repro_item1.cpp" $OBJS_vg -o "$TMP/vg/repro1"
  valgrind --tool=memcheck --track-origins=yes --error-exitcode=99 "$TMP/vg/repro1"
fi

mkdir -p "$TMP/tsan"
cat > "$TMP/tsan/tsan_cond_fix.hpp" << 'EOF'
#include <bits/c++config.h>
#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
EOF
compile_objs tsan "-fsanitize=thread -include $TMP/tsan/tsan_cond_fix.hpp"
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1"
echo "== Repro 3..4 + skipped_reuse + short_stab + sys_lastpage + rescan_recovery (TSan) =="
for n in 3 4; do
  "$CXX" $FLAGS_tsan $INC "$SELF/repro_item$n.cpp" $OBJS_tsan -o "$TMP/tsan/repro$n"
  "$TMP/tsan/repro$n"
done
"$CXX" $FLAGS_tsan $INC "$SELF/repro_skipped_reuse.cpp" $OBJS_tsan -o "$TMP/tsan/repro_skipped_reuse"
"$TMP/tsan/repro_skipped_reuse"
"$CXX" $FLAGS_tsan $INC "$SELF/repro_short_stab.cpp" $OBJS_tsan -o "$TMP/tsan/repro_short_stab"
"$TMP/tsan/repro_short_stab"
"$CXX" $FLAGS_tsan $INC "$SELF/repro_sys_lastpage.cpp" $OBJS_tsan -o "$TMP/tsan/repro_sys_lastpage"
"$TMP/tsan/repro_sys_lastpage"
"$CXX" $FLAGS_tsan $INC "$SELF/repro_rescan_recovery.cpp" $OBJS_tsan -o "$TMP/tsan/repro_rescan_recovery"
"$TMP/tsan/repro_rescan_recovery"
"$CXX" $FLAGS_tsan $INC "$SELF/repro_p1_9_tsan.cpp" $OBJS_tsan -o "$TMP/tsan/repro_p1_9_tsan"
"$TMP/tsan/repro_p1_9_tsan"

echo "→ REPROS PASS"
