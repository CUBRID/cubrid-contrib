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

sh_quote() {
  printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

INC_Q=""
add_inc() {
  if [ -n "$INC_Q" ]; then
    INC_Q="$INC_Q $(sh_quote "-I$1")"
  else
    INC_Q=$(sh_quote "-I$1")
  fi
}
add_sysinc() {
  if [ -n "$INC_Q" ]; then
    INC_Q="$INC_Q $(sh_quote "-isystem") $(sh_quote "$1")"
  else
    INC_Q="$(sh_quote "-isystem") $(sh_quote "$1")"
  fi
}

if [ -n "${SRC:-}" ]; then
  [ -d "$SRC" ] || { echo "build_standalone: SRC directory not found: $SRC" >&2; exit 1; }
  BUILD=${BUILD:-$SRC/build_release}
  add_inc "$ROOT/src"
  for sub in executables storage base compat transaction object parser query connection \
             communication thread monitor session xasl api sp method; do
    add_inc "$SRC/src/$sub"
  done
  if [ ! -f "$BUILD/config.h" ]; then
    echo "build_standalone: $BUILD/config.h not found - falling back to vendored gen/ and stub/ headers" >&2
    add_inc "$HDR_DIR/gen"
    add_inc "$HDR_DIR/stub"
  else
    add_inc "$BUILD"
  fi
  add_inc "$SRC/include"
  add_inc "$SRC/3rdparty/rapidjson/include"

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
  add_inc "$ROOT/src"
  add_sysinc "$HDR_DIR/gen"
  add_sysinc "$HDR_DIR/stub"
  add_sysinc "$HDR_DIR/include"
  for sub in base compat storage thread transaction; do
    add_sysinc "$HDR_DIR/src/$sub"
  done

  HDR_SHA=$(awk -F= '/^COMMIT_SHA=/{print $2; exit}' "$HDR_DIR/HEADER_SOURCE.txt")
  HDR_REF=$(printf '%s' "$HDR_SHA" | cut -c1-12)
  [ -n "$HDR_REF" ] || HDR_REF="unknown"
  HDR_VER=$(awk -F= '/^ENGINE_VERSION=/{print $2; exit}' "$HDR_DIR/HEADER_SOURCE.txt")
  [ -n "$HDR_VER" ] || HDR_VER="unknown"
  HDR_EXT_DEF=""
fi

CXXFLAGS_Q=""
add_flag() {
  if [ -n "$CXXFLAGS_Q" ]; then
    CXXFLAGS_Q="$CXXFLAGS_Q $(sh_quote "$1")"
  else
    CXXFLAGS_Q=$(sh_quote "$1")
  fi
}

for fl in -std=gnu++17 -O2 -march=x86-64 -mtune=generic -Wall -Wextra -DNDEBUG -DVOLMAP_STANDALONE -pthread \
          "-DVOLMAP_VERSION=\"$VOLMAP_VERSION\"" \
          "-DVOLMAP_HEADER_REF=\"$HDR_REF\"" \
          "-DVOLMAP_HEADER_VERSION=\"$HDR_VER\""; do
  add_flag "$fl"
done
if [ -n "$HDR_EXT_DEF" ]; then
  add_flag "$HDR_EXT_DEF"
fi
if [ -n "$EXTRA_CXXFLAGS" ]; then
  # Intentional word split for caller-supplied EXTRA_CXXFLAGS.
  # shellcheck disable=SC2086
  for fl in $EXTRA_CXXFLAGS; do
    add_flag "$fl"
  done
fi

if [ "${1:-}" = "--print-env" ]; then
  printf 'VOLMAP_CXX=%s\n' "$(sh_quote "$CXX")"
  printf 'VOLMAP_CXXFLAGS_Q=%s\n' "$(sh_quote "$CXXFLAGS_Q")"
  printf 'VOLMAP_INC_Q=%s\n' "$(sh_quote "$INC_Q")"
  exit 0
fi

SRCS="
src/core/Options.cpp
src/core/FormatUtil.cpp
src/core/DatabaseConfig.cpp
src/storage/VolumeLayout.cpp
src/storage/FdCache.cpp
src/storage/Volume.cpp
src/storage/FileEntry.cpp
src/storage/FileRegistry.cpp
src/storage/VolumeRepository.cpp
src/storage/BufferPoolSnapshot.cpp
src/storage/FileDiscovery.cpp
src/storage/DeepScanner.cpp
src/storage/RecordInspector.cpp
src/monitor/ProcessMonitor.cpp
src/monitor/DiskIoMonitor.cpp
src/analysis/FragmentationAnalyzer.cpp
src/analysis/DiagnosticsEngine.cpp
src/render/CellModel.cpp
src/render/BatchReporter.cpp
src/render/JsonReporter.cpp
src/tui/TerminalGuard.cpp
src/tui/GridWindow.cpp
src/tui/PreviewPanel.cpp
src/tui/DrilldownOverlay.cpp
src/tui/FileListOverlay.cpp
src/tui/HelpPager.cpp
src/tui/WorkerPool.cpp
src/tui/InteractiveViewer.cpp
src/app/VolmapApp.cpp
src/app/main.cpp
"

LOG=$(mktemp "${TMPDIR:-/tmp}/volmap-build.XXXXXX")
OBJDIR=$(mktemp -d "${TMPDIR:-/tmp}/volmap-obj.XXXXXX")
trap 'rm -rf "$LOG" "$OBJDIR"' EXIT
rm -f "$OUT"

cd "$ROOT"

# Compile each translation unit in parallel when possible.
OBJS=""
PIDS=""
FAIL=0
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
RUNNING=0
for f in $SRCS; do
  oname="$(basename "$f" .cpp).o"
  OBJS="$OBJS $oname"
  obj="$OBJDIR/$oname"
  (
    eval "set -- $CXXFLAGS_Q $INC_Q"
    "$CXX" "$@" -c "$f" -o "$obj" >"$obj.log" 2>&1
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

set -- -pthread
for oname in $OBJS; do
  set -- "$@" "$OBJDIR/$oname"
done
LDFLAGS_Q=""
if [ -n "$EXTRA_LDFLAGS" ]; then
  # Intentional word split for caller-supplied EXTRA_LDFLAGS.
  # shellcheck disable=SC2086
  for fl in $EXTRA_LDFLAGS; do
    LDFLAGS_Q="$LDFLAGS_Q $(sh_quote "$fl")"
  done
fi

if (eval "set -- \"\$@\" -static-libstdc++ -static-libgcc -static $LDFLAGS_Q -o \"\$OUT\""; "$CXX" "$@") >>"$LOG" 2>&1; then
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
  if ! (eval "set -- \"\$@\" -static-libstdc++ -static-libgcc $LDFLAGS_Q -o \"\$OUT\""; "$CXX" "$@") >>"$LOG" 2>&1; then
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
