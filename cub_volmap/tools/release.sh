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
# release.sh - build and package a cub_volmap release for GitHub Releases.
#
#   1. builds the release binary with tools/build_release.sh: fully static
#      clang++ + LLVM runtimes (libc++, libc++abi, libunwind, compiler-rt) + musl
#      with zero GNU runtime objects and no kernel floor, so the one file runs on
#      x86-64 Linux without installing anything (actual RHEL/CentOS 6 / kernel 2.6.32
#      runtime unverified; VOLMAP_VERSION=<version>),
#   2. checks --version / --help, PT_INTERP absence and NT_GNU_ABI_TAG absence,
#   3. packages dist/cub_volmap-<version>-linux-x86_64.tar.gz (+ .sha256) with
#      LICENSE, NOTICE, README.md and docs/usage.md, and also dist/cub_volmap
#      (+ cub_volmap.sha256): the bare binary, for a one-line download,
#   4. writes dist/RELEASE_NOTES-<version>.md with the header provenance and
#      checksums filled in; the "Changes" section is left for the author,
#   5. prints the git tag / gh release commands (runs them with --publish).
#
# Usage:
#   sh tools/release.sh <version> [--publish] [--glibc [--allow-dynamic]]
#     <version>        e.g. 0.7 or 0.7.1 (no leading "v"); the git tag is cub_volmap-v<version>
#     --publish        after packaging, run `gh release create --draft` with the assets
#                      (needs an authenticated gh; the tag must already be pushed)
#     --glibc          build with tools/build_standalone.sh (host g++, glibc static)
#                      instead of musl; the binary then needs kernel >= 3.2 and is
#                      not a release build (the check in step 2 is relaxed)
#     --allow-dynamic  with --glibc: accept a glibc-dynamic binary
#
# Environment: VOLMAP_VERSION is set from <version>; SRC, JOBS, VOLMAP_CACHE_DIR,
# CC and CXX pass through to tools/build_release.sh (CXX too, for --glibc).
# The GitHub Actions workflow (tools/ci/cub_volmap-release.yml) runs this script
# unchanged with pinned clang-22.
set -eu
SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/.." && pwd)

usage() {
  awk '/^# release\.sh/{p=1} p{if(!/^#/) exit; print}' "$0"
}

case "${1:-}" in
  -h|--help) usage; exit 0 ;;
esac

VERSION=${1:-}
PUBLISH=0
GLIBC=0
ALLOW_DYNAMIC=0
shift $(( $# > 0 ? 1 : 0 ))
for a in "$@"; do
  case "$a" in
    --publish) PUBLISH=1 ;;
    --glibc) GLIBC=1 ;;
    --allow-dynamic) ALLOW_DYNAMIC=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "release: unknown argument: $a" >&2; exit 1 ;;
  esac
done

case "$VERSION" in
  "") echo "release: version required, e.g. sh tools/release.sh 0.7" >&2; exit 1 ;;
  v*) echo "release: give the version without a leading 'v' (got '$VERSION')" >&2; exit 1 ;;
esac
NL='
'
case "$VERSION" in
  *"$NL"*) echo "release: version must not contain newlines" >&2; exit 1 ;;
esac
if ! printf '%s' "$VERSION" | grep -Eq '^[0-9]+\.[0-9]+(\.[0-9]+)?([-.][0-9A-Za-z.-]+)?$'; then
  echo "release: version must look like 0.7, 0.7.1 or 0.8.0-rc1 (got '$VERSION')" >&2
  exit 1
fi

if [ "$ALLOW_DYNAMIC" -eq 1 ] && [ "$GLIBC" -eq 0 ]; then
  echo "release: --allow-dynamic only applies with --glibc" >&2; exit 1
fi

TAG="cub_volmap-v$VERSION"
DIST="$ROOT/dist"
STAGE_NAME="cub_volmap-$VERSION"
STAGE="$DIST/$STAGE_NAME"
TARBALL="$DIST/cub_volmap-$VERSION-linux-x86_64.tar.gz"
BARE="$DIST/cub_volmap"
NOTES="$DIST/RELEASE_NOTES-$VERSION.md"

for f in LICENSE NOTICE LICENSES/musl-COPYRIGHT LICENSES/llvm-LICENSE.TXT README.md docs/usage.md third_party/cubrid_headers/HEADER_SOURCE.txt; do
  [ -f "$ROOT/$f" ] || { echo "release: missing $f" >&2; exit 1; }
done

# Warn when the tag already exists but points elsewhere, or when the default
# version in build_standalone.sh lags behind the one being released.
if git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  if git -C "$ROOT" rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
    if [ "$(git -C "$ROOT" rev-list -n 1 "$TAG")" != "$(git -C "$ROOT" rev-parse HEAD)" ]; then
      echo "release: warning: tag $TAG exists and does not point at HEAD" >&2
    fi
  fi
  if [ -n "$(git -C "$ROOT" status --porcelain -uno -- src tools third_party docs README.md 2>/dev/null)" ]; then
    echo "release: warning: uncommitted changes in the release tree" >&2
  fi
fi
# shellcheck disable=SC2016
DEFAULT_VER=$(sed -n 's/^VOLMAP_VERSION=\${VOLMAP_VERSION:-\(.*\)}$/\1/p' "$SELF/build_standalone.sh")
if [ -n "$DEFAULT_VER" ] && [ "$DEFAULT_VER" != "$VERSION" ]; then
  echo "release: note: build_standalone.sh default version is $DEFAULT_VER, releasing $VERSION" >&2
fi

rm -rf "$STAGE" "$TARBALL" "$TARBALL.sha256" "$BARE" "$BARE.sha256" "$NOTES"
mkdir -p "$STAGE/docs"

BIN="$STAGE/cub_volmap"
if [ "$GLIBC" -eq 1 ]; then
  echo "== 1. build (VOLMAP_VERSION=$VERSION, --glibc: tools/build_standalone.sh)"
  VOLMAP_VERSION="$VERSION" OUT="$BIN" sh "$SELF/build_standalone.sh"
else
  echo "== 1. build (VOLMAP_VERSION=$VERSION, clang+LLVM+musl static: tools/build_release.sh)"
  VOLMAP_VERSION="$VERSION" OUT="$BIN" sh "$SELF/build_release.sh"
fi

echo "== 2. binary checks"
VER_LINE=$("$BIN" --version)
case "$VER_LINE" in
  "cub_volmap $VERSION ("*) echo "  ok  $VER_LINE" ;;
  *) echo "release: --version does not report $VERSION: $VER_LINE" >&2; exit 1 ;;
esac
"$BIN" --help >/dev/null 2>&1 || { echo "release: --help failed" >&2; exit 1; }
echo "  ok  --help"
if readelf -l "$BIN" 2>/dev/null | grep -q INTERP; then
  if [ "$ALLOW_DYNAMIC" -eq 1 ]; then
    echo "  warning: glibc-dynamic binary accepted (--allow-dynamic)" >&2
  else
    echo "release: binary is not static (has PT_INTERP); install glibc-static/libstdc++-static or pass --allow-dynamic" >&2
    exit 1
  fi
else
  echo "  ok  static (no PT_INTERP, no shared library)"
fi
if readelf -n "$BIN" 2>/dev/null | grep -q NT_GNU_ABI_TAG; then
  if [ "$GLIBC" -eq 1 ]; then
    echo "  warning: NT_GNU_ABI_TAG present - kernel >= 3.2 required (--glibc build)" >&2
  else
    echo "release: NT_GNU_ABI_TAG present - this is not a musl release build" >&2; exit 1
  fi
else
  echo "  ok  no NT_GNU_ABI_TAG (no kernel floor; actual RHEL/CentOS 6 runtime unverified)"
fi
if command -v strip >/dev/null 2>&1; then
  strip "$BIN"
  echo "  ok  stripped ($(wc -c < "$BIN") bytes)"
else
  echo "  warning: strip not found - shipping unstripped binary" >&2
fi

echo "== 3. package"
mkdir -p "$STAGE/LICENSES"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$ROOT/README.md" "$STAGE/"
cp "$ROOT/LICENSES/musl-COPYRIGHT" "$ROOT/LICENSES/llvm-LICENSE.TXT" "$STAGE/LICENSES/"
cp "$ROOT/docs/usage.md" "$STAGE/docs/"
cp "$ROOT/third_party/cubrid_headers/HEADER_SOURCE.txt" "$STAGE/HEADER_SOURCE.txt"
# Cross-check packaged third-party license texts against the cached build sources when available.
if [ "$GLIBC" -eq 0 ]; then
  TC_CACHE="${VOLMAP_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/cub_volmap-toolchain}"
  for lic_pair in "musl-COPYRIGHT:LICENSES/musl-COPYRIGHT" "llvm-LICENSE.TXT:LICENSES/llvm-LICENSE.TXT"; do
    src_name="${lic_pair%%:*}"
    repo_rel="${lic_pair#*:}"
    cached_lic=$(find "$TC_CACHE" -maxdepth 3 -path "*/licenses/$src_name" -type f 2>/dev/null | head -n 1 || true)
    if [ -n "$cached_lic" ]; then
      if ! cmp -s "$cached_lic" "$ROOT/$repo_rel"; then
        echo "release: $repo_rel does not match cached build source $cached_lic" >&2
        exit 1
      fi
    fi
  done
  echo "  ok  LICENSES/ matches cached toolchain originals"
fi
chmod 0755 "$BIN"
chmod 0644 "$STAGE/LICENSE" "$STAGE/NOTICE" "$STAGE/README.md" "$STAGE/docs/usage.md" \
  "$STAGE/HEADER_SOURCE.txt" "$STAGE/LICENSES/musl-COPYRIGHT" "$STAGE/LICENSES/llvm-LICENSE.TXT"
# Deterministic archive: fixed owner, sorted names, mtime from the commit when available.
MTIME="${SOURCE_DATE_EPOCH:-}"
if [ -z "$MTIME" ] && git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  MTIME=$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || true)
fi
TAR_OPTS="--owner=0 --group=0 --numeric-owner"
if tar --version 2>/dev/null | grep -q GNU; then
  TAR_OPTS="$TAR_OPTS --sort=name"
  [ -n "$MTIME" ] && TAR_OPTS="$TAR_OPTS --mtime=@$MTIME"
fi
# shellcheck disable=SC2086
( cd "$DIST" && tar $TAR_OPTS -czf "$TARBALL" "$STAGE_NAME" )
( cd "$DIST" && sha256sum "$(basename "$TARBALL")" > "$TARBALL.sha256" )
SHA=$(cut -d' ' -f1 "$TARBALL.sha256")
echo "  ok  $TARBALL ($(wc -c < "$TARBALL") bytes)"
echo "  ok  sha256 $SHA"
# The bare binary as a second asset: one curl, chmod, run.
cp "$BIN" "$BARE"
chmod 0755 "$BARE"
( cd "$DIST" && sha256sum "$(basename "$BARE")" > "$BARE.sha256" )
BARE_SHA=$(cut -d' ' -f1 "$BARE.sha256")
echo "  ok  $BARE ($(wc -c < "$BARE") bytes)"
echo "  ok  sha256 $BARE_SHA"

echo "== 4. release notes"
HDR_SHA=$(awk -F= '/^COMMIT_SHA=/{print $2; exit}' "$ROOT/third_party/cubrid_headers/HEADER_SOURCE.txt")
HDR_DATE=$(awk -F= '/^COMMIT_DATE=/{print $2; exit}' "$ROOT/third_party/cubrid_headers/HEADER_SOURCE.txt")
HDR_ENGINE=$(awk -F= '/^ENGINE_VERSION=/{print $2; exit}' "$ROOT/third_party/cubrid_headers/HEADER_SOURCE.txt")
SUPPORTED=$(printf '%s' "$VER_LINE" | sed -n 's/.*supported volumes: \([^)]*\)).*/\1/p')
cat > "$NOTES" <<EOF
# cub_volmap $VERSION

Read-only, zero-lock visualizer and inspector for CUBRID volume files.

## Changes

<!-- fill in before publishing: one line per user-visible change, newest first -->
-

## Supported volumes

- CUBRID volume layouts: $SUPPORTED (out-of-range versions open best-effort with exit code 3)
- Built against vendored CUBRID develop headers: commit \`$HDR_SHA\` ($HDR_DATE, engine $HDR_ENGINE)

## Install

One static Linux x86-64 binary (clang + libc++ / libc++abi / libunwind / compiler-rt + musl, zero GNU runtime objects, no \`PT_INTERP\`, no \`NT_GNU_ABI_TAG\` kernel floor). Actual runtime on RHEL/CentOS 6 (kernel 2.6.32) is unverified.

\`\`\`sh
# binary only
curl -LO https://github.com/${GITHUB_REPOSITORY:-CUBRID/cubrid-contrib}/releases/download/$TAG/cub_volmap
chmod +x cub_volmap && ./cub_volmap --version
# $VER_LINE

# binary + docs
curl -LO https://github.com/${GITHUB_REPOSITORY:-CUBRID/cubrid-contrib}/releases/download/$TAG/$(basename "$TARBALL")
tar xzf $(basename "$TARBALL") && $STAGE_NAME/cub_volmap --version
\`\`\`

## Assets

| File | Contents |
|---|---|
| \`cub_volmap\` | the binary alone (static, clang + LLVM runtimes + musl) |
| \`$(basename "$TARBALL")\` | the same binary with LICENSE, NOTICE, LICENSES/, README.md, docs/usage.md, HEADER_SOURCE.txt |
| \`cub_volmap.sha256\`, \`$(basename "$TARBALL").sha256\` | SHA-256 checksums (\`sha256sum -c <file>.sha256\`) |

### SHA-256

\`\`\`
$BARE_SHA  cub_volmap
$SHA  $(basename "$TARBALL")
\`\`\`

The binary needs only read access to the volume files; it never connects to cub_server.
EOF
echo "  ok  $NOTES (fill in the Changes section)"

echo "== 5. publish"
cat <<EOF
Tag and push (if not done yet):
  git tag -a $TAG -m "cub_volmap $VERSION"
  git push origin $TAG

Create the GitHub release as a draft, then edit the Changes section and publish:
  gh release create $TAG "$BARE" "$BARE.sha256" "$TARBALL" "$TARBALL.sha256" \\
     --draft --title "cub_volmap $VERSION" --notes-file "$NOTES"
EOF
if [ "$PUBLISH" -eq 1 ]; then
  command -v gh >/dev/null 2>&1 || { echo "release: gh not found" >&2; exit 1; }
  gh auth status >/dev/null 2>&1 || { echo "release: gh is not authenticated (gh auth login)" >&2; exit 1; }
  gh release create "$TAG" "$BARE" "$BARE.sha256" "$TARBALL" "$TARBALL.sha256" --draft --title "cub_volmap $VERSION" --notes-file "$NOTES"
  echo "  ok  draft release $TAG created"
fi
