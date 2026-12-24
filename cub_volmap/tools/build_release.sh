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
# build_release.sh - build the official release binary: a fully static cub_volmap
#                    compiled with clang++ and linked exclusively against LLVM runtimes
#                    (libc++, libc++abi, libunwind, compiler-rt) and musl built from
#                    pinned official sources. Zero GNU runtime objects (no libstdc++,
#                    libgcc, libgcc_eh, or GCC crtbegin/crtend).
#
# Usage:
#   sh tools/build_release.sh                          # vendored headers, pinned sources cached
#   SRC=/path/to/cubrid-src sh tools/build_release.sh  # local CUBRID checkout headers
#
# Environment variables:
#   OUT              Output binary path (default: <repo>/cub_volmap)
#   MAP_OUT          Optional path to copy the linker map file
#   VOLMAP_VERSION   Version string embedded in --version (default: 0.7)
#   VOLMAP_CACHE_DIR Download & built-toolchain cache dir
#                    (default: ${XDG_CACHE_HOME:-$HOME/.cache}/cub_volmap-toolchain)
#   CC, CXX          clang / clang++ binaries (default: clang, clang++)
#   SRC, BUILD       Optional external CUBRID checkout and build dir
#   JOBS             Parallel build jobs (default: nproc)
#   SHOW_WARNINGS    Set to 1 to print compiler warnings on stderr
#   EXTRA_CXXFLAGS   Additional compile flags appended
#   EXTRA_LDFLAGS    Additional link flags appended
set -eu

usage() {
  awk '/^# build_release\.sh/{p=1} p{if(!/^#/) exit; sub(/^# ?/,""); print}' "$0"
}

case "${1:-}" in
  -h|--help) usage; exit 0 ;;
esac

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
HDR_DIR="$ROOT/third_party/cubrid_headers"
OUT=${OUT:-$ROOT/cub_volmap}
MAP_OUT=${MAP_OUT:-}
VOLMAP_VERSION=${VOLMAP_VERSION:-0.7}
CC_BIN=${CC:-clang}
CXX_BIN=${CXX:-clang++}
EXTRA_CXXFLAGS=${EXTRA_CXXFLAGS:-}
EXTRA_LDFLAGS=${EXTRA_LDFLAGS:-}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

# Pinned official upstream source versions, URLs, and SHA-256 checksums.
# Cross-checked against independent upstream/distro manifests (not self-computed from downloads):
#   musl-1.2.6.tar.gz:
#     - Buildroot package/musl/musl.hash (calculated after PGP verify of musl-1.2.6.tar.gz.asc;
#       also COPYRIGHT sha256 b870108ec5e7790e9f9919064f1b9421d62d5f9b0e6c230c6adf7ea2da62e97b)
#     - Void Linux srcpkgs/musl/template (sha256 match)
#     - Gentoo sys-libs/musl/Manifest & Alpine main/musl/APKBUILD
#       (sha512 1adad96eddb3a2eb0cacb3e363b0046568925fcdd75cf8b0503f2139df1f693d64730779ca0ce8131b7624ab2d37f4247bb1d3393c523de6e30d2b1d7732555c)
MUSL_VERSION="1.2.6"
MUSL_TAR="musl-${MUSL_VERSION}.tar.gz"
MUSL_URL="https://musl.libc.org/releases/${MUSL_TAR}"
MUSL_FALLBACK_URL="https://sources.buildroot.net/musl/${MUSL_TAR}"
MUSL_SHA256="d585fd3b613c66151fc3249e8ed44f77020cb5e6c1e635a616d3f9f82460512a"

#   llvm-project-22.1.8.src.tar.xz:
#     - GitHub Release API digest (releases/tags/llvmorg-22.1.8, paired with .sig & .jsonl attestation)
#     - Gentoo llvm-core/llvm/Manifest (size 167061596;
#       sha512 2615b20ba08534f83ab8ecc7b5ba43b5f1dfcf9cdb2534a32fcdbf0ccdd9a008b46276e45ef26ed9377f65b5e4ae89ea798f3863fd034484b5715140f3a7b35c)
LLVM_VERSION="22.1.8"
LLVM_TAR="llvm-project-${LLVM_VERSION}.src.tar.xz"
LLVM_URL="https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/${LLVM_TAR}"
LLVM_SHA256="922f1817a0df7b1489272d18134ee0087a8b068828f87ac63b9861b1a9965888"

CACHE_DIR=${VOLMAP_CACHE_DIR:-"${XDG_CACHE_HOME:-$HOME/.cache}/cub_volmap-toolchain"}
DL_DIR="$CACHE_DIR/downloads"
TARGET_TRIPLE="x86_64-unknown-linux-musl"

for tool in "$CC_BIN" "$CXX_BIN" cmake ninja curl tar make sha256sum readelf; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "build_release: required tool not found: $tool" >&2
    exit 1
  fi
done

CLANG_VER_LINE=$("$CXX_BIN" --version | head -n 1)
CLANG_TAG=$(printf '%s' "$CLANG_VER_LINE" | sed -n 's/.*version \([0-9][0-9.]*\).*/\1/p')
[ -n "$CLANG_TAG" ] || CLANG_TAG="unknown"
TC_KEY="musl-${MUSL_VERSION}-llvm-${LLVM_VERSION}-clang-${CLANG_TAG}-x86_64"
TC_DIR="$CACHE_DIR/$TC_KEY"
SYSROOT="$TC_DIR/sysroot"
LLVM_INST="$TC_DIR/llvm"
LIC_DIR="$TC_DIR/licenses"
STAMP="$TC_DIR/.built-ok"

verify_sha256() {
  file="$1"
  want="$2"
  label="$3"
  got=$(sha256sum "$file" | awk '{print $1}')
  if [ "$got" != "$want" ]; then
    echo "build_release: SHA-256 mismatch for $label (got $got, want $want)" >&2
    exit 1
  fi
}

fetch_pinned() {
  dest="$1"
  want="$2"
  primary="$3"
  fallback="${4:-}"
  label=$(basename "$dest")
  mkdir -p "$DL_DIR"
  if [ -f "$dest" ]; then
    if [ "$(sha256sum "$dest" | awk '{print $1}')" = "$want" ]; then
      echo "  cached: $label (SHA-256 verified)"
      return 0
    fi
    echo "build_release: cached $label failed SHA-256 verification - aborting" >&2
    exit 1
  fi
  tmp_dl="${dest}.tmp.$$"
  rm -f "$tmp_dl"
  echo "  downloading: $primary"
  if ! curl -fsSL --connect-timeout 20 --max-time 600 "$primary" -o "$tmp_dl"; then
    rm -f "$tmp_dl"
    if [ -n "$fallback" ]; then
      echo "  primary failed; downloading mirror: $fallback"
      if ! curl -fsSL --connect-timeout 20 --max-time 600 "$fallback" -o "$tmp_dl"; then
        rm -f "$tmp_dl"
        echo "build_release: failed to download $label from primary and fallback URLs" >&2
        exit 1
      fi
    else
      echo "build_release: failed to download $label from $primary" >&2
      exit 1
    fi
  fi
  if [ "$(sha256sum "$tmp_dl" | awk '{print $1}')" != "$want" ]; then
    got=$(sha256sum "$tmp_dl" | awk '{print $1}')
    rm -f "$tmp_dl"
    echo "build_release: SHA-256 mismatch for $label (got $got, want $want)" >&2
    exit 1
  fi
  mv "$tmp_dl" "$dest"
  echo "  verified: $label ($want)"
}

build_toolchain() {
  echo "== preparing pinned non-GNU musl toolchain ($TC_KEY) =="
  fetch_pinned "$DL_DIR/$MUSL_TAR" "$MUSL_SHA256" "$MUSL_URL" "$MUSL_FALLBACK_URL"
  fetch_pinned "$DL_DIR/$LLVM_TAR" "$LLVM_SHA256" "$LLVM_URL" ""

  TC_WORK=$(mktemp -d "${TMPDIR:-/tmp}/volmap-tc-build.XXXXXX")
  trap 'rm -rf "$TC_WORK"' EXIT

  rm -rf "$TC_DIR"
  mkdir -p "$SYSROOT/usr/include" "$SYSROOT/usr/lib" "$LLVM_INST" "$LIC_DIR"

  # 1. Build musl from official pinned source using clang (never host /usr/local/musl).
  echo "  building musl $MUSL_VERSION with $CC_BIN ..."
  tar -xzf "$DL_DIR/$MUSL_TAR" -C "$TC_WORK"
  MUSL_SRC="$TC_WORK/musl-${MUSL_VERSION}"
  [ -f "$MUSL_SRC/COPYRIGHT" ] || { echo "build_release: musl COPYRIGHT missing" >&2; exit 1; }
  cp "$MUSL_SRC/COPYRIGHT" "$LIC_DIR/musl-COPYRIGHT"
  AR_BIN=$(command -v llvm-ar 2>/dev/null || command -v ar)
  RANLIB_BIN=$(command -v llvm-ranlib 2>/dev/null || command -v ranlib)
  (
    cd "$MUSL_SRC"
    CC="$CC_BIN" \
    AR="$AR_BIN" \
    RANLIB="$RANLIB_BIN" \
    CROSS_COMPILE="" \
    CFLAGS="--target=$TARGET_TRIPLE -O2 -march=x86-64 -mtune=generic -Qunused-arguments" \
    ./configure \
      --prefix="$SYSROOT/usr" \
      --disable-shared \
      --enable-static \
      --disable-wrapper \
      --target="$TARGET_TRIPLE"
    AR="$AR_BIN" RANLIB="$RANLIB_BIN" CROSS_COMPILE="" ZERO_AR_DATE=1 make -j"$JOBS" install
  ) >"$TC_WORK/musl-build.log" 2>&1 || {
    tail -n 40 "$TC_WORK/musl-build.log" >&2
    echo "build_release: musl $MUSL_VERSION build failed" >&2
    exit 1
  }

  # Symlink Linux kernel UAPI headers only (no glibc headers enter the sysroot).
  for h in linux asm asm-generic; do
    if [ -d "/usr/include/$h" ]; then
      ln -sfn "/usr/include/$h" "$SYSROOT/usr/include/$h"
    fi
  done

  # 2. Extract and build LLVM runtimes (compiler-rt, libunwind, libcxxabi, libcxx) against musl sysroot.
  echo "  extracting LLVM $LLVM_VERSION runtimes ..."
  LLVM_TOP="llvm-project-${LLVM_VERSION}.src"
  tar -xf "$DL_DIR/$LLVM_TAR" -C "$TC_WORK" \
    "$LLVM_TOP/runtimes" \
    "$LLVM_TOP/cmake" \
    "$LLVM_TOP/llvm/cmake" \
    "$LLVM_TOP/libc" \
    "$LLVM_TOP/compiler-rt" \
    "$LLVM_TOP/libunwind" \
    "$LLVM_TOP/libcxxabi" \
    "$LLVM_TOP/libcxx"
  LLVM_SRC="$TC_WORK/$LLVM_TOP"
  cp "$LLVM_SRC/libcxx/LICENSE.TXT" "$LIC_DIR/llvm-LICENSE.TXT"
  cp "$LLVM_SRC/libcxxabi/LICENSE.TXT" "$LIC_DIR/libcxxabi-LICENSE.TXT"
  cp "$LLVM_SRC/libunwind/LICENSE.TXT" "$LIC_DIR/libunwind-LICENSE.TXT"
  cp "$LLVM_SRC/compiler-rt/LICENSE.TXT" "$LIC_DIR/compiler-rt-LICENSE.TXT"

  echo "  building LLVM $LLVM_VERSION runtimes (compiler-rt;libunwind;libcxxabi;libcxx) ..."
  cmake -S "$LLVM_SRC/runtimes" -B "$TC_WORK/llvm-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$LLVM_INST" \
    -DCMAKE_C_COMPILER="$CC_BIN" \
    -DCMAKE_CXX_COMPILER="$CXX_BIN" \
    -DCMAKE_SYSROOT="$SYSROOT" \
    -DCMAKE_C_COMPILER_TARGET="$TARGET_TRIPLE" \
    -DCMAKE_CXX_COMPILER_TARGET="$TARGET_TRIPLE" \
    -DCMAKE_ASM_COMPILER_TARGET="$TARGET_TRIPLE" \
    -DCMAKE_C_FLAGS="-march=x86-64 -mtune=generic" \
    -DCMAKE_CXX_FLAGS="-march=x86-64 -mtune=generic" \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DLLVM_ENABLE_RUNTIMES="compiler-rt;libunwind;libcxxabi;libcxx" \
    -DCOMPILER_RT_BUILD_BUILTINS=ON \
    -DCOMPILER_RT_BUILD_CRT=ON \
    -DCOMPILER_RT_BUILD_SANITIZERS=OFF \
    -DCOMPILER_RT_BUILD_XRAY=OFF \
    -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
    -DCOMPILER_RT_BUILD_PROFILE=OFF \
    -DCOMPILER_RT_BUILD_MEMPROF=OFF \
    -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF \
    -DCOMPILER_RT_BUILD_ORC=OFF \
    -DCOMPILER_RT_BUILD_GWP_ASAN=OFF \
    -DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON \
    -DLIBUNWIND_ENABLE_SHARED=OFF \
    -DLIBUNWIND_ENABLE_STATIC=ON \
    -DLIBUNWIND_USE_COMPILER_RT=ON \
    -DLIBCXXABI_ENABLE_SHARED=OFF \
    -DLIBCXXABI_ENABLE_STATIC=ON \
    -DLIBCXXABI_USE_LLVM_UNWINDER=ON \
    -DLIBCXXABI_USE_COMPILER_RT=ON \
    -DLIBCXX_HAS_MUSL_LIBC=ON \
    -DLIBCXX_ENABLE_SHARED=OFF \
    -DLIBCXX_ENABLE_STATIC=ON \
    -DLIBCXX_USE_COMPILER_RT=ON \
    -DLIBCXX_CXX_ABI=libcxxabi \
    -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
    -DLIBCXX_INCLUDE_TESTS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF \
    -DLIBUNWIND_INCLUDE_TESTS=OFF \
    -DCOMPILER_RT_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    >"$TC_WORK/llvm-cmake.log" 2>&1 || {
    tail -n 40 "$TC_WORK/llvm-cmake.log" >&2
    echo "build_release: LLVM runtimes cmake failed" >&2
    exit 1
  }
  ninja -j"$JOBS" -C "$TC_WORK/llvm-build" install >"$TC_WORK/llvm-ninja.log" 2>&1 || {
    tail -n 40 "$TC_WORK/llvm-ninja.log" >&2
    echo "build_release: LLVM runtimes ninja build failed" >&2
    exit 1
  }

  printf 'MUSL_VERSION=%s\nMUSL_SHA256=%s\nLLVM_VERSION=%s\nLLVM_SHA256=%s\nCLANG=%s\n' \
    "$MUSL_VERSION" "$MUSL_SHA256" "$LLVM_VERSION" "$LLVM_SHA256" "$CLANG_VER_LINE" > "$STAMP"
  rm -rf "$TC_WORK"
  trap - EXIT
  echo "  cached toolchain ready: $TC_DIR"
}

if [ ! -f "$STAMP" ]; then
  build_toolchain
else
  # Verify pinned source checksums match the stamp.
  if ! grep -qx "MUSL_SHA256=$MUSL_SHA256" "$STAMP" || ! grep -qx "LLVM_SHA256=$LLVM_SHA256" "$STAMP"; then
    echo "build_release: cached toolchain stamp does not match pinned SHA-256; rebuilding" >&2
    build_toolchain
  fi
fi

# Locate CRT and builtins inside the cached LLVM install (never host GCC paths).
CRTBEGIN=$(find "$LLVM_INST" -name 'clang_rt.crtbegin-x86_64.o' -o -name 'clang_rt.crtbegin.o' | head -n 1)
CRTEND=$(find "$LLVM_INST" -name 'clang_rt.crtend-x86_64.o' -o -name 'clang_rt.crtend.o' | head -n 1)
BUILTINS=$(find "$LLVM_INST" -name 'libclang_rt.builtins-x86_64.a' -o -name 'libclang_rt.builtins.a' | head -n 1)
for req in "$SYSROOT/usr/lib/crt1.o" "$SYSROOT/usr/lib/crti.o" "$SYSROOT/usr/lib/crtn.o" \
           "$SYSROOT/usr/lib/libc.a" "$LLVM_INST/lib/libc++.a" "$LLVM_INST/lib/libc++abi.a" \
           "$LLVM_INST/lib/libunwind.a" "$CRTBEGIN" "$CRTEND" "$BUILTINS"; do
  if [ -z "$req" ] || [ ! -f "$req" ]; then
    echo "build_release: missing required runtime artifact: ${req:-<empty>}" >&2
    exit 1
  fi
done

echo "using compiler: $CXX_BIN ($CLANG_VER_LINE)"
echo "using toolchain cache: $TC_DIR"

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
  [ -d "$SRC" ] || { echo "build_release: SRC directory not found: $SRC" >&2; exit 1; }
  BUILD=${BUILD:-$SRC/build_release}
  add_inc "$ROOT/src"
  for sub in executables storage base compat transaction object parser query connection \
             communication thread monitor session xasl api sp method; do
    add_sysinc "$SRC/src/$sub"
  done
  if [ ! -f "$BUILD/config.h" ]; then
    echo "build_release: $BUILD/config.h not found - falling back to vendored gen/ and stub/ headers" >&2
    add_sysinc "$HDR_DIR/gen"
    add_sysinc "$HDR_DIR/stub"
  else
    add_sysinc "$BUILD"
  fi
  add_sysinc "$SRC/include"
  add_sysinc "$SRC/3rdparty/rapidjson/include"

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
  [ -f "$HDR_DIR/HEADER_SOURCE.txt" ] || { echo "build_release: missing $HDR_DIR/HEADER_SOURCE.txt" >&2; exit 1; }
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

for fl in "--target=$TARGET_TRIPLE" "--sysroot=$SYSROOT" \
          -nostdinc++ -isystem "$LLVM_INST/include/c++/v1" \
          -std=gnu++17 -O2 -march=x86-64 -mtune=generic \
          -Wall -Wextra -DNDEBUG -DVOLMAP_STANDALONE -pthread \
          "-ffile-prefix-map=$ROOT=." \
          "-DVOLMAP_VERSION=\"$VOLMAP_VERSION\"" \
          "-DVOLMAP_HEADER_REF=\"$HDR_REF\"" \
          "-DVOLMAP_HEADER_VERSION=\"$HDR_VER\""; do
  add_flag "$fl"
done
[ -n "$HDR_EXT_DEF" ] && add_flag "$HDR_EXT_DEF"
if [ -n "$EXTRA_CXXFLAGS" ]; then
  # Intentional word split for caller-supplied EXTRA_CXXFLAGS.
  # shellcheck disable=SC2086
  for fl in $EXTRA_CXXFLAGS; do
    add_flag "$fl"
  done
fi

SRCS=$(sed -n '/^SRCS="/,/^"/p' "$SELF/build_standalone.sh" | sed '1d;$d')
[ -n "$SRCS" ] || { echo "build_release: failed to read SRCS from build_standalone.sh" >&2; exit 1; }

LOG=$(mktemp "${TMPDIR:-/tmp}/volmap-rel-build.XXXXXX")
OBJDIR=$(mktemp -d "${TMPDIR:-/tmp}/volmap-rel-obj.XXXXXX")
MAP_FILE="$OBJDIR/cub_volmap.map"
trap 'rm -rf "$LOG" "$OBJDIR"' EXIT
rm -f "$OUT"

cd "$ROOT"
OBJS=""
PIDS=""
FAIL=0
RUNNING=0
for f in $SRCS; do
  oname="$(basename "$f" .cpp).o"
  OBJS="$OBJS $oname"
  obj="$OBJDIR/$oname"
  (
    eval "set -- $CXXFLAGS_Q $INC_Q"
    "$CXX_BIN" "$@" -c "$f" -o "$obj" >"$obj.log" 2>&1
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
  echo "build_release: compilation failed" >&2
  exit 1
fi

set -- "--target=$TARGET_TRIPLE" "--sysroot=$SYSROOT" \
  -nostdlib -static -no-pie -Qunused-arguments -Wl,-z,stack-size=2097152 -Wl,--build-id=none -s \
  "-Wl,-Map=$MAP_FILE"
if [ -n "$EXTRA_LDFLAGS" ]; then
  # Intentional word split for caller-supplied EXTRA_LDFLAGS.
  # shellcheck disable=SC2086
  for fl in $EXTRA_LDFLAGS; do
    set -- "$@" "$fl"
  done
fi
set -- "$@" "$SYSROOT/usr/lib/crt1.o" "$SYSROOT/usr/lib/crti.o" "$CRTBEGIN"
for oname in $OBJS; do
  set -- "$@" "$OBJDIR/$oname"
done
set -- "$@" \
  "$LLVM_INST/lib/libc++.a" "$LLVM_INST/lib/libc++abi.a" "$LLVM_INST/lib/libunwind.a" \
  "$BUILTINS" "$SYSROOT/usr/lib/libc.a" \
  "$CRTEND" "$SYSROOT/usr/lib/crtn.o" \
  -o "$OUT"

if ! "$CXX_BIN" "$@" >>"$LOG" 2>&1; then
  cat "$LOG" >&2
  echo "build_release: static link failed" >&2
  exit 1
fi

if [ -s "$LOG" ] && [ "${SHOW_WARNINGS:-0}" = "1" ]; then
  cat "$LOG" >&2
fi

[ -x "$OUT" ] || { echo "build_release: compiler reported success but $OUT is missing" >&2; exit 1; }
if [ -n "$MAP_OUT" ]; then
  mkdir -p "$(dirname "$MAP_OUT")"
  cp "$MAP_FILE" "$MAP_OUT"
fi

echo "built: $OUT"
file "$OUT" | cut -c1-120

echo
echo "== non-GNU & portability check (RHEL/CentOS 6 / kernel 2.6.32 runtime unverified) =="
ls -lh "$OUT"

# 1. Verify linker map contains zero GNU runtime objects.
GNU_HITS=$(grep -E 'libstdc\+\+|libgcc(_eh|_s)?\.a|/libgcc|(^|/)crtbegin[^/]*\.o|(^|/)crtend[^/]*\.o' "$MAP_FILE" | grep -v 'clang_rt\.crt' || true)
if [ -n "$GNU_HITS" ]; then
  echo "build_release: FAIL - GNU runtime object found in linker map:" >&2
  printf '%s\n' "$GNU_HITS" | head -n 20 >&2
  exit 1
fi
echo "  ok  link map: 0 GNU runtime objects (no libstdc++, libgcc, libgcc_eh, GCC crtbegin/crtend)"

# 2. Verify .comment section has no GCC trace.
COMMENT=$(readelf -p .comment "$OUT" 2>/dev/null || true)
if printf '%s\n' "$COMMENT" | grep -qi 'GCC'; then
  echo "build_release: FAIL - GCC trace found in .comment section:" >&2
  printf '%s\n' "$COMMENT" >&2
  exit 1
fi
echo "  ok  .comment: 0 GCC traces"

# 3. Verify static (no PT_INTERP) and no glibc kernel floor (NT_GNU_ABI_TAG).
if readelf -l "$OUT" 2>/dev/null | grep -q "INTERP"; then
  echo "build_release: FAIL - $OUT has a PT_INTERP segment" >&2
  exit 1
fi
echo "  ok  static: no PT_INTERP (no dynamic loader, no shared library)"
if readelf -n "$OUT" 2>/dev/null | grep -q "NT_GNU_ABI_TAG"; then
  echo "build_release: FAIL - $OUT carries NT_GNU_ABI_TAG" >&2
  readelf -n "$OUT" | grep -A3 "NT_GNU_ABI_TAG" >&2
  exit 1
fi
echo "  ok  ABI tag: none (no kernel version floor; actual RHEL/CentOS 6 / 2.6.32 runtime unverified)"
echo "  GNU_STACK: $(readelf -l "$OUT" 2>/dev/null | grep -A1 "GNU_STACK" | tr '\n' ' ' | sed 's/  */ /g')"
