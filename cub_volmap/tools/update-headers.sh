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
# update-headers.sh - check or update vendored CUBRID headers in
#                     third_party/cubrid_headers/.
#
# Usage:
#   sh tools/update-headers.sh --check             # diff vs latest develop (no writes)
#   REF=v11.4.7 sh tools/update-headers.sh --check # diff vs specific tag/commit
#   SRC=/path/to/cubrid sh tools/update-headers.sh --check
#   sh tools/update-headers.sh --update [--build]  # update from latest develop
#   SRC=/path/to/cubrid sh tools/update-headers.sh --update [--build]
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)
HDR_DIR="$ROOT/third_party/cubrid_headers"

GIT_URL=${GIT_URL:-https://github.com/CUBRID/cubrid.git}
RAW_REPO=${RAW_REPO:-https://raw.githubusercontent.com/CUBRID/cubrid}
API_BASE=${API_BASE:-https://api.github.com/repos/CUBRID/cubrid}

HEADERS="
include/system.h
src/base/error_code.h
src/base/memory_alloc.h
src/base/memory_cwrapper.h
src/base/memory_hash.h
src/base/object_representation_constants.h
src/base/porting.h
src/base/porting_inline.hpp
src/compat/cache_time.h
src/compat/db_multi_threads_connections.h
src/compat/dbtype_def.h
src/storage/file_io.h
src/storage/oid.h
src/storage/storage_common.h
src/thread/thread_compat.hpp
src/transaction/log_lsa.hpp
"

# Upstream engine files mirrored by src/ondisk/storage_ondisk_layout.hpp.
STRUCT_SOURCES="
src/storage/disk_manager.c
src/storage/file_manager.h
src/storage/file_manager.c
src/storage/slotted_page.h
src/storage/oos_file.hpp
"

MODE=""
DO_BUILD=0
for arg in "$@"; do
  case "$arg" in
    --check)  MODE="check" ;;
    --update) MODE="update" ;;
    --build)  DO_BUILD=1 ;;
    -h|--help)
      awk '/^# update-headers\.sh -/{p=1} p{if(!/^#/) exit; sub(/^# ?/, ""); print}' "$0"
      exit 0
      ;;
    *)
      echo "update-headers: unknown option '$arg'" >&2
      exit 64
      ;;
  esac
done
[ -n "$MODE" ] || MODE="check"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-hdrs.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
STAGE="$TMP/stage"
mkdir -p "$STAGE"

COMMIT_SHA=""
COMMIT_DATE="unknown"
ENGINE_VERSION="unknown"
REPO_REC="https://github.com/CUBRID/cubrid"
OLD_SHA=$(awk -F= '/^COMMIT_SHA=/{print $2; exit}' "$HDR_DIR/HEADER_SOURCE.txt" 2>/dev/null || true)

if [ -n "${SRC:-}" ]; then
  if [ ! -d "$SRC" ]; then
    echo "update-headers: SRC directory not found: $SRC" >&2
    exit 1
  fi
  if ! git -C "$SRC" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "update-headers: SRC is not a git repository: $SRC" >&2
    exit 1
  fi
  DIRTY=$(git -C "$SRC" status --porcelain -- VERSION $HEADERS)
  if [ -n "$DIRTY" ]; then
    if [ "$MODE" = "update" ]; then
      echo "update-headers: refusing to update from SRC with uncommitted changes in target files:" >&2
      printf '%s\n' "$DIRTY" >&2
      exit 1
    fi
    echo "update-headers: warning: SRC has uncommitted changes in target files (--check only):" >&2
    printf '%s\n' "$DIRTY" >&2
  fi
  COMMIT_SHA=$(git -C "$SRC" rev-parse HEAD)
  COMMIT_DATE=$(git -C "$SRC" show -s --format=%cI HEAD 2>/dev/null || echo "unknown")
  if [ -f "$SRC/VERSION" ]; then
    ENGINE_VERSION=$(tr -d ' \t\r\n' < "$SRC/VERSION")
  elif [ -f "$SRC/BUILD_NUMBER" ]; then
    ENGINE_VERSION=$(tr -d ' \t\r\n' < "$SRC/BUILD_NUMBER")
  fi
  for h in $HEADERS; do
    if [ ! -s "$SRC/$h" ]; then
      echo "update-headers: missing or empty header in SRC: $SRC/$h" >&2
      exit 1
    fi
    mkdir -p "$STAGE/$(dirname "$h")"
    cp "$SRC/$h" "$STAGE/$h"
  done
else
  WANT_REF=${REF:-develop}
  case "$WANT_REF" in
    [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F])
      COMMIT_SHA="$WANT_REF"
      ;;
    *)
      LS_OUT=$(git ls-remote "$GIT_URL" "refs/heads/$WANT_REF" "refs/tags/$WANT_REF" 2>/dev/null || true)
      COMMIT_SHA=$(printf '%s\n' "$LS_OUT" | awk 'NR==1 { print $1 }')
      if [ -z "$COMMIT_SHA" ]; then
        # Try peeled tag if annotated tag matched or raw ref lookup failed.
        LS_OUT=$(git ls-remote "$GIT_URL" "$WANT_REF^{}" "$WANT_REF" 2>/dev/null || true)
        COMMIT_SHA=$(printf '%s\n' "$LS_OUT" | awk 'NR==1 { print $1 }')
      fi
      # Prefer peeled commit for annotated tags when ^{} exists.
      PEELED=$(printf '%s\n' "$LS_OUT" | awk '/\^\{\}$/ { print $1; exit }')
      [ -n "$PEELED" ] && COMMIT_SHA="$PEELED"
      ;;
  esac
  if [ -z "$COMMIT_SHA" ]; then
    echo "update-headers: failed to resolve ref '$WANT_REF' from $GIT_URL" >&2
    exit 1
  fi

  COMMIT_DATE=$(curl -fsSL "$API_BASE/commits/$COMMIT_SHA" 2>/dev/null \
    | sed -n 's/.*"date": *"\([^"]*\)".*/\1/p' | tail -n 1 || true)
  [ -n "$COMMIT_DATE" ] || COMMIT_DATE="unknown"

  if curl -fsSL "$RAW_REPO/$COMMIT_SHA/VERSION" -o "$TMP/VERSION" 2>/dev/null && [ -s "$TMP/VERSION" ]; then
    ENGINE_VERSION=$(tr -d ' \t\r\n' < "$TMP/VERSION")
  elif curl -fsSL "$RAW_REPO/$COMMIT_SHA/BUILD_NUMBER" -o "$TMP/VERSION" 2>/dev/null && [ -s "$TMP/VERSION" ]; then
    ENGINE_VERSION=$(tr -d ' \t\r\n' < "$TMP/VERSION")
  fi

  for h in $HEADERS; do
    mkdir -p "$STAGE/$(dirname "$h")"
    if ! curl -fsSL "$RAW_REPO/$COMMIT_SHA/$h" -o "$STAGE/$h" || [ ! -s "$STAGE/$h" ]; then
      echo "update-headers: failed to fetch $h at $COMMIT_SHA (existing headers left untouched)" >&2
      rm -f "$STAGE/$h"
      exit 1
    fi
  done
fi

echo "resolved headers: sha=$COMMIT_SHA date=$COMMIT_DATE version=$ENGINE_VERSION"

DIFF_FOUND=0
for h in $HEADERS; do
  if [ ! -f "$HDR_DIR/$h" ]; then
    echo "MISSING in vendored tree: $h"
    DIFF_FOUND=1
  elif ! cmp -s "$HDR_DIR/$h" "$STAGE/$h"; then
    echo "CHANGED: $h"
    diff -u "$HDR_DIR/$h" "$STAGE/$h" || true
    DIFF_FOUND=1
  fi
done

if [ "$MODE" = "check" ]; then
  STRUCT_DIFF=0
  if [ -n "$OLD_SHA" ] && [ "$OLD_SHA" != "$COMMIT_SHA" ]; then
    if [ -n "${SRC:-}" ]; then
      if git -C "$SRC" cat-file -e "$OLD_SHA^{commit}" 2>/dev/null; then
        for s in $STRUCT_SOURCES; do
          SD=$(git -C "$SRC" diff -U3 "$OLD_SHA" "$COMMIT_SHA" -- "$s" || true)
          if [ -n "$SD" ]; then
            echo "STRUCT SOURCE CHANGED (review src/ondisk/storage_ondisk_layout.hpp): $s"
            printf '%s\n' "$SD"
            STRUCT_DIFF=1
          fi
        done
      else
        echo "note: baseline commit $OLD_SHA not in local SRC; compare STRUCT_COPY_SOURCES manually vs $COMMIT_SHA"
      fi
    else
      if ! curl -fsSL "$RAW_REPO/$OLD_SHA/src/base/porting.h" -o /dev/null 2>/dev/null; then
        echo "note: baseline commit $OLD_SHA not reachable on $RAW_REPO; compare STRUCT_COPY_SOURCES manually vs $COMMIT_SHA"
      else
        mkdir -p "$TMP/old_struct" "$TMP/new_struct"
        for s in $STRUCT_SOURCES; do
          mkdir -p "$TMP/old_struct/$(dirname "$s")" "$TMP/new_struct/$(dirname "$s")"
          has_old=0; has_new=0
          curl -fsSL "$RAW_REPO/$OLD_SHA/$s" -o "$TMP/old_struct/$s" 2>/dev/null && has_old=1 || true
          curl -fsSL "$RAW_REPO/$COMMIT_SHA/$s" -o "$TMP/new_struct/$s" 2>/dev/null && has_new=1 || true
          if [ "$has_old" -eq 1 ] && [ "$has_new" -eq 1 ]; then
            if ! cmp -s "$TMP/old_struct/$s" "$TMP/new_struct/$s"; then
              echo "STRUCT SOURCE CHANGED (review src/ondisk/storage_ondisk_layout.hpp): $s"
              diff -u "$TMP/old_struct/$s" "$TMP/new_struct/$s" || true
              STRUCT_DIFF=1
            fi
          elif [ "$has_old" -ne "$has_new" ]; then
            echo "STRUCT SOURCE ADDED/REMOVED between $OLD_SHA and $COMMIT_SHA: $s"
            STRUCT_DIFF=1
          fi
        done
      fi
    fi
  fi

  if [ "$DIFF_FOUND" -eq 0 ] && [ "$STRUCT_DIFF" -eq 0 ]; then
    echo "headers and struct-copy sources match vendored baseline ($COMMIT_SHA)"
    exit 0
  fi
  [ "$DIFF_FOUND" -ne 0 ] && echo "header differences found vs vendored tree" >&2
  [ "$STRUCT_DIFF" -ne 0 ] && echo "struct-copy upstream source differences found (manual review of src/ondisk/storage_ondisk_layout.hpp required)" >&2
  exit 2
fi

for h in $HEADERS; do
  mkdir -p "$HDR_DIR/$(dirname "$h")"
  cp "$STAGE/$h" "$HDR_DIR/$h"
done

{
  printf 'REPO_URL=%s\n' "$REPO_REC"
  printf 'COMMIT_SHA=%s\n' "$COMMIT_SHA"
  printf 'COMMIT_DATE=%s\n' "$COMMIT_DATE"
  printf 'ENGINE_VERSION=%s\n' "$ENGINE_VERSION"
  printf 'LICENSE=Apache-2.0\n\n'
  printf 'FILES:\n'
  for h in $HEADERS; do
    printf '%s\n' "$h"
  done
  printf '\nGENERATED_FILES (standalone Linux x86-64 build, not upstream originals):\n'
  printf 'gen/config.h\n'
  printf 'gen/version.h\n'
  printf '\nSTUB_FILES (minimal unused declarations, not upstream originals):\n'
  printf 'stub/numeric_opfunc.h\n'
  printf 'stub/sha1.h\n'
  printf '\nSTRUCT_COPY_SOURCES (mirrored in src/ondisk/storage_ondisk_layout.hpp):\n'
  for s in $STRUCT_SOURCES; do
    printf '%s\n' "$s"
  done
} > "$HDR_DIR/HEADER_SOURCE.txt"

MAJ=$(printf '%s' "$ENGINE_VERSION" | cut -d. -f1)
MIN=$(printf '%s' "$ENGINE_VERSION" | cut -d. -f2)
PAT=$(printf '%s' "$ENGINE_VERSION" | cut -d. -f3)
case "$MAJ" in ''|*[!0-9]*) MAJ=0 ;; esac
case "$MIN" in ''|*[!0-9]*) MIN=0 ;; esac
case "$PAT" in ''|*[!0-9]*) PAT=0 ;; esac
REL_STR="$MAJ.$MIN.$PAT"
MAJ_STR="$MAJ.$MIN"
cat > "$HDR_DIR/gen/version.h" <<EOF
/* Generated standalone version header (not an upstream CUBRID file). */
#ifndef _VERSION_H_
#define _VERSION_H_
#define MAJOR_VERSION $MAJ
#define MINOR_VERSION $MIN
#define PATCH_VERSION $PAT
#define EXTRA_VERSION 0
#define MAJOR_RELEASE_STRING $MAJ_STR
#define RELEASE_STRING $REL_STR
#define BUILD_NUMBER "$ENGINE_VERSION"
#define BUILD_OS "Linux"
#define BUILD_TYPE "release"
#define PACKAGE_STRING "CUBRID $ENGINE_VERSION"
#define PRODUCT_STRING "$ENGINE_VERSION"
#define VERSION_STRING "$ENGINE_VERSION-standalone"
#endif
EOF

echo "updated $HDR_DIR to $COMMIT_SHA ($ENGINE_VERSION)"

if [ "$DO_BUILD" -eq 1 ]; then
  env -u SRC OUT="$TMP/cub_volmap" SHOW_WARNINGS=1 sh "$ROOT/tools/build_standalone.sh"
fi
