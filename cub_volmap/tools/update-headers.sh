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
#   SRC=/path/to/cubrid sh tools/update-headers.sh --check       # local clone (work tree, or REF= in it)
#   BASE=<commit> sh tools/update-headers.sh --check             # baseline other than HEADER_SOURCE.txt
#   sh tools/update-headers.sh --update [--build]  # update from latest develop
#   SRC=/path/to/cubrid sh tools/update-headers.sh --update [--build]
#
# --check compares, one definition at a time, everything listed in tools/mirrored-defs.txt between the baseline
# commit and upstream. Comments and white space do not count.
#
# Exit codes (--check), the first that applies:
#   2  blocking: a listed definition differs, or DISK_STORAGE_FORMAT_REVISION > VOLMAP_MAX_STORAGE_FORMAT
#   3  blocking: a definition was not found, something could not be fetched or compared, or
#      tools/mirrored-defs.txt misses a copy (check-mirrored-defs.sh)
#   4  warning only: the files changed, no listed definition did
#   0  match
#   1  wrong SRC or a broken tool tree, 64 unknown option
#
# Not caught: the engine using an unchanged definition differently (e.g. a new meaning of a reserved field), and
# a size that changes through conditional compilation or through a type defined elsewhere that is not listed.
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

DEFS_LIST="$ROOT/tools/mirrored-defs.txt"
DEFS_AWK="$ROOT/tools/mirrored-defs.awk"
# Engine files holding the listed definitions, and the ones of them that are not vendored.
DEF_SOURCES=$(awk '!/^(#|ignore )/ && NF == 4 { print $2 }' "$DEFS_LIST" | sort -u)
STRUCT_SOURCES=$(awk '!/^(#|ignore )/ && NF == 4 && $4 != "vendored" { print $2 }' "$DEFS_LIST" | sort -u)
for h in $HEADERS; do
  STRUCT_SOURCES=$(printf '%s\n' "$STRUCT_SOURCES" | grep -vxF "$h" || true)
done

# Parse maximum supported storage format from the single source of truth in CubridHeaders.hpp.
MAX_FMT=$(awk '/^#define[ \t]+VOLMAP_MAX_STORAGE_FORMAT[ \t]+[0-9]+/ { print $3; exit }' "$ROOT/src/ondisk/CubridHeaders.hpp" 2>/dev/null || true)
case "$MAX_FMT" in
  ''|*[!0-9]*)
    echo "update-headers: failed to parse VOLMAP_MAX_STORAGE_FORMAT from src/ondisk/CubridHeaders.hpp" >&2
    exit 1
    ;;
esac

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

# "could not compare" has its own exit code in --check
RC_FAIL=1
[ "$MODE" != "check" ] || RC_FAIL=3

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
  DIRTY=""
  # shellcheck disable=SC2086
  [ -n "${REF:-}" ] || DIRTY=$(git -C "$SRC" status --porcelain -- VERSION $HEADERS $STRUCT_SOURCES src/storage/disk_manager.h)
  if [ -n "$DIRTY" ]; then
    if [ "$MODE" = "update" ]; then
      echo "update-headers: refusing to update from SRC with uncommitted changes in target files:" >&2
      printf '%s\n' "$DIRTY" >&2
      exit 1
    fi
    echo "update-headers: warning: SRC has uncommitted changes in target files (--check only):" >&2
    printf '%s\n' "$DIRTY" >&2
  fi
  if ! COMMIT_SHA=$(git -C "$SRC" rev-parse --verify -q "${REF:-HEAD}^{commit}"); then
    echo "update-headers: ${REF:-HEAD} not found in SRC" >&2
    exit "$RC_FAIL"
  fi
  COMMIT_DATE=$(git -C "$SRC" show -s --format=%cI "$COMMIT_SHA" 2>/dev/null || echo "unknown")
  # REF reads that commit; without it the work tree is read
  src_get() {
    if [ -n "${REF:-}" ]; then git -C "$SRC" show "$COMMIT_SHA:$1" 2>/dev/null; else cat "$SRC/$1" 2>/dev/null; fi
  }
  ENGINE_VERSION=$( { src_get VERSION || src_get BUILD_NUMBER || echo unknown; } | tr -d ' \t\r\n')
  for h in $HEADERS; do
    mkdir -p "$STAGE/$(dirname "$h")"
    if ! src_get "$h" > "$STAGE/$h" || [ ! -s "$STAGE/$h" ]; then
      echo "update-headers: missing or empty header in SRC: $h" >&2
      exit "$RC_FAIL"
    fi
  done
else
  WANT_REF=${REF:-develop}
  case "$WANT_REF" in
    [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F])
      COMMIT_SHA="$WANT_REF"
      ;;
    *)
      LS_OUT=$(git ls-remote "$GIT_URL" "refs/heads/$WANT_REF" "refs/tags/$WANT_REF" "refs/tags/$WANT_REF^{}" 2>/dev/null || true)
      COMMIT_SHA=$(printf '%s\n' "$LS_OUT" | awk 'NR==1 { print $1 }')
      if [ -z "$COMMIT_SHA" ]; then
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
    exit "$RC_FAIL"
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
      exit "$RC_FAIL"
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
  FMT_MISMATCH=0
  DEF_DIFF=0
  UNVERIFIED=0
  SRC_DIFF=0
  OLD_SHA=${BASE:-$OLD_SHA}

  # get_file <commit> <path> <out>; an absent or unreadable file fails
  get_file() {
    mkdir -p "$(dirname "$3")"
    if [ -n "${SRC:-}" ]; then
      git -C "$SRC" show "$1:$2" > "$3" 2>/dev/null
    else
      curl -fsSL --retry 2 "$RAW_REPO/$1/$2" -o "$3" 2>/dev/null
    fi && [ -s "$3" ] || { rm -f "$3"; return 1; }
  }
  # get_new <path> <out>; the work tree of SRC when no REF is given, even if HEAD is the baseline
  get_new() {
    if [ -z "${SRC:-}" ]; then get_file "$COMMIT_SHA" "$1" "$2"; return; fi
    mkdir -p "$(dirname "$2")"
    src_get "$1" > "$2" && [ -s "$2" ] || { rm -f "$2"; return 1; }
  }

  if ! sh "$ROOT/tools/check-mirrored-defs.sh"; then
    UNVERIFIED=1
  fi

  UPSTREAM_FMT=""
  if get_new src/storage/disk_manager.h "$TMP/disk_manager.h"; then
    UPSTREAM_FMT=$(awk '/^#define[ \t]+DISK_STORAGE_FORMAT_REVISION[ \t]+[0-9]+/ { print $3; exit }' "$TMP/disk_manager.h")
  fi
  case "$UPSTREAM_FMT" in
    ''|*[!0-9]*)
      echo "UNVERIFIED: could not read DISK_STORAGE_FORMAT_REVISION from src/storage/disk_manager.h at $COMMIT_SHA"
      UNVERIFIED=1
      ;;
    *)
      echo "storage format: upstream=$UPSTREAM_FMT max_supported=$MAX_FMT"
      if [ "$UPSTREAM_FMT" -gt "$MAX_FMT" ]; then
        echo "FORMAT MISMATCH: upstream DISK_STORAGE_FORMAT_REVISION ($UPSTREAM_FMT) > VOLMAP_MAX_STORAGE_FORMAT ($MAX_FMT)" >&2
        FMT_MISMATCH=1
      fi
      ;;
  esac

  for s in $DEF_SOURCES; do
    names=$(awk -v f="$s" '!/^(#|ignore )/ && NF == 4 && $2 == f && !seen[$1]++ { printf "%s ", $1 }' "$DEFS_LIST")
    ok=1
    [ -n "$OLD_SHA" ] && get_file "$OLD_SHA" "$s" "$TMP/old/$s" || { echo "UNVERIFIED: no $s at baseline '$OLD_SHA'"; ok=0; }
    get_new "$s" "$TMP/new/$s" || { echo "UNVERIFIED: no $s at $COMMIT_SHA"; ok=0; }
    if [ "$ok" -eq 0 ]; then
      UNVERIFIED=1
      continue
    fi
    awk -v NAMES="$names" -f "$DEFS_AWK" "$TMP/old/$s" > "$TMP/old.defs"
    awk -v NAMES="$names" -f "$DEFS_AWK" "$TMP/new/$s" > "$TMP/new.defs"
    r=$(awk -F '\t' -v f="$s" '
      NR == FNR { o[$1] = $2; next }
      $2 == "-" || o[$1] == "-" || !($1 in o) {
        print "UNVERIFIED: definition not found " (($2 == "-") ? "upstream" : "at the baseline") ": " $1 " (" f ")"; next }
      $2 != o[$1] {
        print "DEFINITION CHANGED: " $1 " (" f ")"
        n = split(o[$1], a, /[;,{]/); m = split($2, b, /[;,{]/)
        for (i = 1; i <= m; i++) cnt[b[i]]++
        for (i = 1; i <= n; i++) if (cnt[a[i]] > 0) cnt[a[i]]--; else print "  - " a[i]
        split("", cnt)
        for (i = 1; i <= n; i++) cnt[a[i]]++
        for (i = 1; i <= m; i++) if (cnt[b[i]] > 0) cnt[b[i]]--; else print "  + " b[i]
        split("", cnt) }' "$TMP/old.defs" "$TMP/new.defs")
    [ -z "$r" ] || printf '%s\n' "$r"
    case "$r" in *"DEFINITION CHANGED:"*) DEF_DIFF=1 ;; esac
    case "$r" in *"UNVERIFIED:"*) UNVERIFIED=1 ;; esac
    if ! cmp -s "$TMP/old/$s" "$TMP/new/$s"; then
      SRC_DIFF=1
      [ -n "$r" ] || echo "SOURCE CHANGED, no listed definition differs: $s"
    fi
  done

  if [ "$FMT_MISMATCH" -ne 0 ] || [ "$DEF_DIFF" -ne 0 ]; then
    echo "on-disk definitions differ from the baseline $OLD_SHA, or the storage format is newer than $MAX_FMT (exit 2)" >&2
    exit 2
  fi
  if [ "$UNVERIFIED" -ne 0 ]; then
    echo "some definitions could not be compared (exit 3)" >&2
    exit 3
  fi
  if [ "$DIFF_FOUND" -ne 0 ] || [ "$SRC_DIFF" -ne 0 ]; then
    echo "WARNING: engine files changed, but no listed on-disk definition did (exit 4)" >&2
    exit 4
  fi
  echo "headers, on-disk definitions and storage format match the baseline ($COMMIT_SHA)"
  exit 0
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
  printf '\nSTRUCT_COPY_SOURCES (definitions listed in tools/mirrored-defs.txt):\n'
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
