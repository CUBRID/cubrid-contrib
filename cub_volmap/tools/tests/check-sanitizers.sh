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
# check-sanitizers.sh - build & run cub_volmap under ASan+UBSan+LSan, TSan,
#                       Valgrind (--track-origins=yes), and optional MSan.
#
# Usage:
#   sh tools/tests/check-sanitizers.sh [all|asan|tsan|valgrind|msan] [db]
set -e

MODE=${1:-all}
DB=${2:-demodb}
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

TMPDIR_SAN=$(mktemp -d "${TMPDIR:-/tmp}/volmap-san.XXXXXX")
trap 'rm -rf "$TMPDIR_SAN"' EXIT

compile_pair() {
  tag=$1
  san_flags=$2
  out_dir="$TMPDIR_SAN/$tag"
  mkdir -p "$out_dir/obj"
  objs=""
  pids=""
  fail=0
  jobs=${JOBS:-$(nproc 2>/dev/null || echo 4)}
  running=0
  cxx_flags="-std=gnu++17 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -DVOLMAP_STANDALONE -pthread $san_flags"

  for f in $LIB_SRCS "$ROOT/src/app/main.cpp" "$SELF/sanitizer_harness.cpp"; do
    b=$(basename "$f" .cpp)
    obj="$out_dir/obj/$b.o"
    if [ "$b" != "main" ] && [ "$b" != "sanitizer_harness" ]; then
      objs="$objs $obj"
    fi
    "$CXX" $cxx_flags $INC -c "$f" -o "$obj" >"$obj.log" 2>&1 &
    pids="$pids $!"
    running=$((running + 1))
    if [ "$running" -ge "$jobs" ]; then
      for p in $pids; do wait "$p" || fail=1; done
      pids=""
      running=0
    fi
  done
  for p in $pids; do wait "$p" || fail=1; done

  for f in $LIB_SRCS "$ROOT/src/app/main.cpp" "$SELF/sanitizer_harness.cpp"; do
    b=$(basename "$f" .cpp)
    [ -s "$out_dir/obj/$b.log" ] && cat "$out_dir/obj/$b.log"
  done
  [ "$fail" -eq 0 ] || { echo "[$tag] compile failed" >&2; exit 1; }

  "$CXX" $cxx_flags $objs "$out_dir/obj/main.o" -o "$out_dir/cub_volmap"
  "$CXX" $cxx_flags $objs "$out_dir/obj/sanitizer_harness.o" -o "$out_dir/harness"
}

run_asan() {
  echo "== [1] ASan + UBSan + LSan =="
  compile_pair asan "-fsanitize=address,undefined -fno-sanitize-recover=all"
  BIN="$TMPDIR_SAN/asan/cub_volmap"
  HARNESS="$TMPDIR_SAN/asan/harness"

  export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_string_checks=1"
  export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

  VOLMAP="$BIN" sh "$SELF/check-options.sh" lbvdb
  VOLMAP="$BIN" sh "$SELF/check-tracker.sh" "$DB"
  VOLMAP="$BIN" sh "$SELF/check-bufmap-flags.sh"
  "$BIN" --check --format=json -m "$DB" >/dev/null || [ "$?" = 2 ]
  "$BIN" --no-tracker --full-sweep --plain "$DB" >/dev/null
  "$BIN" --deep -V 0 "$DB" >/dev/null
  VOLMAP_REFRESH_LOOPS=2 "$BIN" --plain "$DB" >/dev/null
  "$HARNESS" --mode=memory "$DB"
  echo "→ ASan + UBSan + LSan PASS"
}

run_tsan() {
  echo "== [2] TSan (ThreadSanitizer) =="
  mkdir -p "$TMPDIR_SAN/tsan"
  # glibc 2.34's pthread_cond_clockwait is not intercepted by GCC 11 libtsan;
  # route std::condition_variable waits via pthread_cond_timedwait during TSan builds.
  cat > "$TMPDIR_SAN/tsan/tsan_cond_fix.hpp" << 'EOF'
#include <bits/c++config.h>
#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
EOF
  compile_pair tsan "-fsanitize=thread -include $TMPDIR_SAN/tsan/tsan_cond_fix.hpp"
  BIN="$TMPDIR_SAN/tsan/cub_volmap"
  HARNESS="$TMPDIR_SAN/tsan/harness"

  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1"
  VOLMAP_REFRESH_LOOPS=2 "$BIN" --check --format=json "$DB" >/dev/null || [ "$?" = 2 ]
  "$HARNESS" --mode=tsan "$DB"
  echo "→ TSan PASS"
}

run_valgrind() {
  echo "== [3] Valgrind Memcheck (--track-origins=yes, MSan substitute on GCC) =="
  if ! command -v valgrind >/dev/null 2>&1; then
    echo "→ SKIP (valgrind not installed)"
    return 0
  fi
  compile_pair valgrind ""
  BIN="$TMPDIR_SAN/valgrind/cub_volmap"
  HARNESS="$TMPDIR_SAN/valgrind/harness"
  VG="valgrind --tool=memcheck --track-origins=yes --leak-check=full --show-leak-kinds=definite,possible --errors-for-leak-kinds=definite --error-exitcode=99"

  $VG "$BIN" --check --format=json -m "$DB" >/dev/null 2>"$TMPDIR_SAN/vg1.log" || {
    rc=$?
    [ "$rc" = 2 ] || { cat "$TMPDIR_SAN/vg1.log" >&2; exit 1; }
  }
  $VG "$BIN" --no-tracker --deep -V 0 "$DB" >/dev/null
  $VG "$HARNESS" --mode=memory "$DB"
  echo "→ Valgrind Memcheck (--track-origins=yes) PASS"
}

run_msan() {
  echo "== [4] MSan (MemorySanitizer) =="
  if command -v clang++ >/dev/null 2>&1; then
    echo "  found $(command -v clang++), testing MSan link..."
    if echo 'int main(){return 0;}' | clang++ -x c++ - -fsanitize=memory -fsanitize-memory-track-origins -o "$TMPDIR_SAN/msan_probe" 2>/dev/null; then
      CXX=clang++ compile_pair msan "-fsanitize=memory -fsanitize-memory-track-origins -fno-sanitize-recover=all"
      "$TMPDIR_SAN/msan/harness" --mode=memory "$DB"
      echo "→ MSan PASS"
      return 0
    fi
  fi
  echo "→ SKIP (clang++ MSan runtime not installed; covered by Valgrind --track-origins=yes)"
}

case "$MODE" in
  asan)     run_asan ;;
  tsan)     run_tsan ;;
  valgrind) run_valgrind ;;
  msan)     run_msan ;;
  all)
    run_asan
    run_tsan
    run_valgrind
    run_msan
    ;;
  *)
    echo "usage: $0 [all|asan|tsan|valgrind|msan] [db]" >&2
    exit 1
    ;;
esac
