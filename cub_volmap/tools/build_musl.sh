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
# build_musl.sh - build the release binary: a fully static cub_volmap linked against
#                 musl with x86_64-linux-musl-g++. No glibc, no NT_GNU_ABI_TAG kernel
#                 floor, baseline x86-64 ISA, 2MB ELF stack - targets older x86-64 Linux
#                 without libraries to install (actual RHEL/CentOS 6 / kernel 2.6.32
#                 runtime unverified). tools/release.sh builds with this script.
#
# Usage:
#   sh tools/build_musl.sh                          # vendored headers, offline
#   SRC=/path/to/cubrid-src sh tools/build_musl.sh  # local CUBRID checkout headers
#
# Toolchain lookup order: $CXX, x86_64-linux-musl-g++ on PATH, $MUSL_TOOLCHAIN/bin.
# When none is found the musl.cc cross toolchain is downloaded into $MUSL_TOOLCHAIN
# and verified against MUSL_SHA256 (pinned below; override with MUSL_URL/MUSL_SHA256
# to use another build of the toolchain). VOLMAP_VERSION, SRC, JOBS and
# SHOW_WARNINGS pass through to tools/build_standalone.sh.
set -e

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
OUT=${OUT:-$ROOT/cub_volmap}
MUSL_TOOLCHAIN=${MUSL_TOOLCHAIN:-/opt/x86_64-linux-musl-cross}
MUSL_URL=${MUSL_URL:-https://musl.cc/x86_64-linux-musl-cross.tgz}
# GCC 11.2.1 / musl 1.2.2 build of musl.cc (sha256 of the tarball at the URL above).
MUSL_SHA256=${MUSL_SHA256:-c5d410d9f82a4f24c549fe5d24f988f85b2679b452413a9f7e5f7b956f2fe7ea}

find_musl_cxx() {
  if [ -n "${CXX:-}" ] && [ -x "$CXX" ]; then
    echo "$CXX"
    return 0
  fi
  if command -v x86_64-linux-musl-g++ >/dev/null 2>&1; then
    command -v x86_64-linux-musl-g++
    return 0
  fi
  if [ -x "$MUSL_TOOLCHAIN/bin/x86_64-linux-musl-g++" ]; then
    echo "$MUSL_TOOLCHAIN/bin/x86_64-linux-musl-g++"
    return 0
  fi
  return 1
}

if ! MUSL_CXX=$(find_musl_cxx); then
  if [ -z "$MUSL_SHA256" ]; then
    echo "build_musl: x86_64-linux-musl-g++ not found and MUSL_SHA256 is empty; set MUSL_SHA256=<expected_sha256> to verify and download $MUSL_URL" >&2
    exit 1
  fi
  echo "x86_64-linux-musl-g++ not found; downloading musl cross toolchain from $MUSL_URL ..."
  TMP=$(mktemp -d "${TMPDIR:-/tmp}/musl-toolchain.XXXXXX")
  trap 'rm -rf "$TMP"' EXIT
  if ! curl -fsSL "$MUSL_URL" -o "$TMP/toolchain.tgz"; then
    echo "failed to download musl toolchain from $MUSL_URL" >&2
    exit 1
  fi
  GOT_SHA256=$(sha256sum "$TMP/toolchain.tgz" | awk '{print $1}')
  if [ "$GOT_SHA256" != "$MUSL_SHA256" ]; then
    echo "build_musl: sha256 mismatch for $MUSL_URL (got $GOT_SHA256, want $MUSL_SHA256)" >&2
    exit 1
  fi
  mkdir -p "$TMP/unpack"
  tar -xzf "$TMP/toolchain.tgz" -C "$TMP/unpack"
  FOUND_BIN=$(find "$TMP/unpack" -maxdepth 3 -name "x86_64-linux-musl-g++" -type f | head -n 1)
  [ -n "$FOUND_BIN" ] || { echo "downloaded archive has no x86_64-linux-musl-g++" >&2; exit 1; }
  SRC_TC_ROOT=$(cd "$(dirname "$FOUND_BIN")/.." && pwd)
  mkdir -p "$(dirname "$MUSL_TOOLCHAIN")"
  rm -rf "$MUSL_TOOLCHAIN"
  mv "$SRC_TC_ROOT" "$MUSL_TOOLCHAIN"
  MUSL_CXX="$MUSL_TOOLCHAIN/bin/x86_64-linux-musl-g++"
  echo "installed musl toolchain at $MUSL_TOOLCHAIN"
fi

echo "using compiler: $MUSL_CXX ($("$MUSL_CXX" --version | head -n 1))"

# CentOS 6 portability flags:
#   -march=x86-64 -mtune=generic : baseline x86-64 ISA (runs on older CPUs without SSE4.2/AVX)
#   -no-pie                      : classic ET_EXEC static ELF (avoids ET_DYN static-pie quirks on 2.6 kernels)
#   -Wl,-z,stack-size=2097152    : 2MB thread/process stack under musl (overrides musl's 128KB default)
#   -s                           : strip symbols for compact single-binary deployment
# EXTRA_CXXFLAGS / EXTRA_LDFLAGS from the environment are appended, not substituted.
MUSL_CXXFLAGS="-march=x86-64 -mtune=generic ${EXTRA_CXXFLAGS:-}"
MUSL_LDFLAGS="-no-pie -Wl,-z,stack-size=2097152 -s ${EXTRA_LDFLAGS:-}"

CXX="$MUSL_CXX" \
EXTRA_CXXFLAGS="$MUSL_CXXFLAGS" \
EXTRA_LDFLAGS="$MUSL_LDFLAGS" \
OUT="$OUT" \
sh "$ROOT/tools/build_standalone.sh"

echo
echo "== portability check (no library needed; RHEL/CentOS 6 runtime unverified) =="
ls -lh "$OUT"
if command -v readelf >/dev/null 2>&1; then
  if readelf -l "$OUT" 2>/dev/null | grep -q "INTERP"; then
    echo "build_musl: $OUT has a PT_INTERP segment - not a static executable" >&2
    exit 1
  fi
  echo "  static: no PT_INTERP (no dynamic loader, no shared library)"
  if readelf -n "$OUT" 2>/dev/null | grep -q "NT_GNU_ABI_TAG"; then
    echo "build_musl: $OUT carries NT_GNU_ABI_TAG (glibc kernel floor) - not a musl build" >&2
    readelf -n "$OUT" | grep -A3 "NT_GNU_ABI_TAG" >&2
    exit 1
  fi
  echo "  ABI tag: none (no kernel version floor; actual RHEL/CentOS 6 / 2.6.32 runtime unverified)"
  echo "  GNU_STACK: $(readelf -l "$OUT" 2>/dev/null | grep -A1 "GNU_STACK" | tr '\n' ' ' | sed 's/  */ /g')"
fi
