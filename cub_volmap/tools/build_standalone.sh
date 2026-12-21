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
# build_standalone.sh - build the standalone cub_volmap binary (C++17 OOP modular tree)
#
# By default, builds offline using the vendored CUBRID headers in
# third_party/cubrid_headers/. Set SRC=/path/to/cubrid-src to compile against
# an external CUBRID checkout instead.
set -e
SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
HDR_DIR="$ROOT/third_party/cubrid_headers"
OUT=${OUT:-$ROOT/cub_volmap}
CXX=${CXX:-g++}
EXTRA_CXXFLAGS=${EXTRA_CXXFLAGS:-}
EXTRA_LDFLAGS=${EXTRA_LDFLAGS:-}
VOLMAP_VERSION=${VOLMAP_VERSION:-0.7}

if [ -n "${SRC:-}" ]; then
  [ -d "$SRC" ] || { echo "build_standalone: SRC directory not found: $SRC" >&2; exit 1; }
  BUILD=${BUILD:-$SRC/build_release}
  GEN_INC="-I$BUILD"
  if [ ! -f "$BUILD/config.h" ]; then
    echo "build_standalone: $BUILD/config.h not found - falling back to vendored gen/ and stub/ headers" >&2
    GEN_INC="-I$HDR_DIR/gen -I$HDR_DIR/stub"
  fi
  INC="-I$ROOT/src -I$SRC/src/executables -I$SRC/src/storage -I$SRC/src/base -I$SRC/src/compat \
 -I$SRC/src/transaction -I$SRC/src/object -I$SRC/src/parser -I$SRC/src/query \
 -I$SRC/src/connection -I$SRC/src/communication -I$SRC/src/thread -I$SRC/src/monitor \
 -I$SRC/src/session -I$SRC/src/xasl -I$SRC/src/api -I$SRC/src/sp -I$SRC/src/method \
 $GEN_INC -I$SRC/include -I$SRC/3rdparty/rapidjson/include"

  HDR_REF="unknown"
  if git -C "$SRC" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    HDR_REF=$(git -C "$SRC" rev-parse --short=12 HEAD 2>/dev/null || echo "unknown")
    if [ -n "$(git -C "$SRC" status --porcelain -uno 2>/dev/null)" ]; then
      HDR_REF="$HDR_REF-dirty"
    fi
  fi
  HDR_VER="unknown"
  if [ -f "$SRC/VERSION" ]; then
    HDR_VER=$(tr -d ' \t\r\n' < "$SRC/VERSION")
  elif [ -f "$SRC/BUILD_NUMBER" ]; then
    HDR_VER=$(tr -d ' \t\r\n' < "$SRC/BUILD_NUMBER")
  fi
  HDR_EXT_DEF="-DVOLMAP_HEADER_EXTERNAL"
else
  [ -f "$HDR_DIR/HEADER_SOURCE.txt" ] || { echo "build_standalone: missing $HDR_DIR/HEADER_SOURCE.txt" >&2; exit 1; }
  INC="-I$ROOT/src -I$HDR_DIR/gen -I$HDR_DIR/stub -I$HDR_DIR/include \
 -I$HDR_DIR/src/base -I$HDR_DIR/src/compat -I$HDR_DIR/src/storage \
 -I$HDR_DIR/src/thread -I$HDR_DIR/src/transaction"

  HDR_SHA=$(awk -F= '/^COMMIT_SHA=/{print $2; exit}' "$HDR_DIR/HEADER_SOURCE.txt")
  HDR_REF=$(printf '%s' "$HDR_SHA" | cut -c1-12)
  [ -n "$HDR_REF" ] || HDR_REF="unknown"
  HDR_VER=$(awk -F= '/^ENGINE_VERSION=/{print $2; exit}' "$HDR_DIR/HEADER_SOURCE.txt")
  [ -n "$HDR_VER" ] || HDR_VER="unknown"
  HDR_EXT_DEF=""
fi

SRCS="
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
$ROOT/src/app/main.cpp
"

LOG=$(mktemp "${TMPDIR:-/tmp}/volmap-build.XXXXXX")
OBJDIR=$(mktemp -d "${TMPDIR:-/tmp}/volmap-obj.XXXXXX")
trap 'rm -rf "$LOG" "$OBJDIR"' EXIT
rm -f "$OUT"

VERSION_DEFS="-DVOLMAP_VERSION=\"$VOLMAP_VERSION\" -DVOLMAP_HEADER_REF=\"$HDR_REF\" -DVOLMAP_HEADER_VERSION=\"$HDR_VER\" $HDR_EXT_DEF"
CXXFLAGS="-std=gnu++17 -O2 -march=x86-64 -mtune=generic -Wall -Wextra -DNDEBUG -DVOLMAP_STANDALONE -pthread $VERSION_DEFS $EXTRA_CXXFLAGS"

# Compile each translation unit in parallel when possible.
OBJS=""
PIDS=""
FAIL=0
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
RUNNING=0
for f in $SRCS; do
  obj="$OBJDIR/$(basename "$f" .cpp).o"
  OBJS="$OBJS $obj"
  (
    "$CXX" $CXXFLAGS $INC -c "$f" -o "$obj" >"$obj.log" 2>&1
  ) &
  PIDS="$PIDS $!"
  RUNNING=$((RUNNING + 1))
  if [ "$RUNNING" -ge "$JOBS" ]; then
    for p in $PIDS; do
      wait "$p" || FAIL=1
    done
    PIDS=""
    RUNNING=0
  fi
done
for p in $PIDS; do
  wait "$p" || FAIL=1
done

for f in $SRCS; do
  obj="$OBJDIR/$(basename "$f" .cpp).o"
  [ -s "$obj.log" ] && cat "$obj.log" >>"$LOG"
done

if [ "$FAIL" -ne 0 ]; then
  cat "$LOG" >&2
  echo "build failed: compilation error" >&2
  exit 1
fi

if "$CXX" -pthread $OBJS -static-libstdc++ -static-libgcc -static $EXTRA_LDFLAGS -o "$OUT" >>"$LOG" 2>&1; then
  :
else
  case "$CXX" in
    *musl*)
      cat "$LOG" >&2
      echo "build failed: static link failed under musl toolchain ($CXX)" >&2
      exit 1
      ;;
  esac
  echo "full-static unavailable - building with static libstdc++/libgcc (glibc dynamic)"
  rm -f "$OUT"
  if ! "$CXX" -pthread $OBJS -static-libstdc++ -static-libgcc $EXTRA_LDFLAGS -o "$OUT" >>"$LOG" 2>&1; then
    cat "$LOG" >&2
    echo "build failed: $OUT" >&2
    exit 1
  fi
fi

if [ -s "$LOG" ] && [ "${SHOW_WARNINGS:-0}" = "1" ]; then
  cat "$LOG" >&2
fi

[ -x "$OUT" ] || { echo "compiler reported success but $OUT is missing" >&2; exit 1; }
echo "built: $OUT"; file "$OUT" | cut -c1-100; ldd "$OUT" 2>&1 | head -3

if ldd "$OUT" 2>&1 | grep -qE "not a dynamic executable|statically linked"; then
  echo "  fully static - no glibc requirement"
else
  echo "  glibc-dynamic (glibc-static was unavailable): requires glibc $(objdump -T "$OUT" 2>/dev/null |
    grep -oE 'GLIBC_[0-9.]+' | sort -V | tail -1 | sed 's/GLIBC_//') or newer on the target" >&2
fi
