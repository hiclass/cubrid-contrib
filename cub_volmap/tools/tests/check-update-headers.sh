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
# check-update-headers.sh - exit codes of update-headers.sh --check and the missing-copy guard.
#
# Usage:
#   sh tools/tests/check-update-headers.sh [cubrid-clone]
#
# The guard cases need nothing. The exit code cases need a CUBRID clone that has the baseline commit of
# HEADER_SOURCE.txt; the clone is only read (a shared clone in a temp directory gets the test commits).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
CLONE=${1:-}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-uh.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
FAIL=0
T="$TMP/tool"
mkdir -p "$T"
(cd "$ROOT" && tar cf - src tools third_party) | (cd "$T" && tar xf -)

expect() { # <label> <want> <got> [text wanted in $TMP/out]
  if [ "$2" = "$3" ] && { [ -z "${4:-}" ] || grep -qF -- "$4" "$TMP/out"; }; then
    echo "ok    $1 (exit $3)"
  else
    echo "FAIL  $1: exit $3, expected $2${4:+ with '$4'}"; sed 's/^/      /' "$TMP/out" | tail -n 5; FAIL=1
  fi
}
guard() { rc=0; sh "$T/tools/check-mirrored-defs.sh" > "$TMP/out" 2>&1 || rc=$?; }
restore() { command cp -f "$ROOT/$1" "$T/$1"; }

guard; expect "guard: tree as it is" 0 "$rc"
L=src/ondisk/storage_ondisk_layout.hpp
for def in 'struct new_disk_thing\n{\n  int a;\n};' 'typedef enum\n{\n  NEW_A\n} NEW_KIND;' '#define NEW_CONST 4' \
           'typedef INT32 NEW_SCALAR;' 'static constexpr int kNewConst = 3;'; do
  sed "/^#endif.*_STORAGE_ONDISK/d" "$ROOT/$L" > "$T/$L"; printf "$def\n#endif\n" >> "$T/$L"
  guard; expect "guard: unlisted copy '$(printf "$def" | head -n 1)'" 1 "$rc" "not in the list"
done
restore "$L"
printf '/* [mirror: SOME_ENGINE_THING] */\n' >> "$T/src/core/FormatUtil.cpp"
guard; expect "guard: unlisted marker" 1 "$rc" "SOME_ENGINE_THING"; restore src/core/FormatUtil.cpp
printf 'static int unusedForTest = CUBRID_MAGIC_LOG_INFO[0];\n' >> "$T/src/core/FormatUtil.cpp"
guard; expect "guard: vendored name used but unlisted" 1 "$rc" "CUBRID_MAGIC_LOG_INFO"; restore src/core/FormatUtil.cpp
sed '/^spage_slot /d' "$ROOT/tools/mirrored-defs.txt" > "$T/tools/mirrored-defs.txt"
guard; expect "guard: row removed from the list" 1 "$rc" "spage_slot"; restore tools/mirrored-defs.txt
for n in DB_ALIGN OID_EQ; do                    # headers that had no row, or have none
  sed -E "/^(ignore )?$n /d" "$ROOT/tools/mirrored-defs.txt" > "$T/tools/mirrored-defs.txt"
  guard; expect "guard: used name of any vendored header ($n)" 1 "$rc" "not in the list: $n"
done
restore tools/mirrored-defs.txt
sed "/^#endif.*_STORAGE_ONDISK/d" "$ROOT/$L" > "$T/$L"; printf 'enum class new_scoped : int\n{\n  A\n};\n#endif\n' >> "$T/$L"
guard; expect "guard: unlisted enum class" 1 "$rc" "not in the list: new_scoped"; restore "$L"

def() { printf '%s\n' "$2" | awk -v NAMES="$1" -f "$T/tools/mirrored-defs.awk" > "$TMP/out"; rc=0
  printf '%s\t%s\n' "$1" "$3" | cmp -s - "$TMP/out" || rc=1; }
def M '#define M(a) \
  ((a) + 1)   // note' '|M(a)((a)+ 1)'
expect "extract: // comment in a continued #define" 0 "$rc"
def thing 'const char *u = "/*"; const char b = '"'}'"';
struct thing { int a; /* } */ int b; };' 'struct thing{int a;int b;}'
expect "extract: comment marks and a brace in literals before it" 0 "$rc"
def KIND 'typedef enum { A = '"'}'"', B = '"'\\''"', C } KIND;' "{A='}',B='\\'',C}"
expect "extract: brace and escaped quote as enumerator values" 0 "$rc"

BASE_SHA=$(awk -F= '/^COMMIT_SHA=/ { print $2; exit }' "$ROOT/third_party/cubrid_headers/HEADER_SOURCE.txt")
if [ -z "$CLONE" ] || ! git -C "$CLONE" cat-file -e "$BASE_SHA^{commit}" 2>/dev/null; then
  echo "SKIPPED  exit code cases: no clone with commit $BASE_SHA given"
  [ "$FAIL" -eq 0 ] && echo "-> PASS (guard only)" || { echo "-> FAIL"; exit 1; }
  exit 0
fi
E="$TMP/engine"
git clone -q --shared --no-checkout "$CLONE" "$E"
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@localhost GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@localhost
edit() { # <file> <sed script>, or "-" to delete: prints the new commit
  git -C "$E" read-tree "$BASE_SHA"
  if [ "$2" = "-" ]; then
    git -C "$E" update-index --force-remove "$1"
  else
    git -C "$E" show "$BASE_SHA:$1" > "$TMP/a"
    sed "$2" "$TMP/a" > "$TMP/b"
    cmp -s "$TMP/a" "$TMP/b" && { echo "test edit changed nothing in $1" >&2; exit 1; }
    git -C "$E" update-index --cacheinfo "100644,$(git -C "$E" hash-object -w "$TMP/b"),$1"
  fi
  git -C "$E" commit-tree "$(git -C "$E" write-tree)" -p "$BASE_SHA" -m test
}
run() { rc=0; SRC="$E" REF="$1" sh "$T/tools/update-headers.sh" --check > "$TMP/out" 2>&1 || rc=$?; }

run "$BASE_SHA"; expect "check: same commit" 0 "$rc"
c=$(edit src/storage/slotted_page.h 's/unsigned int record_length:14;/unsigned int record_length:15;/')
run "$c"; expect "check: copied structure changed" 2 "$rc" "DEFINITION CHANGED: spage_slot"
c=$(edit src/storage/heap_file.c 's/^#define HEAP_PAGE_FLAG_BESTSPACE.*/#define HEAP_PAGE_FLAG_BESTSPACE 0x00000004/')
run "$c"; expect "check: constant in heap_file.c changed" 2 "$rc" "DEFINITION CHANGED: HEAP_PAGE_FLAG_BESTSPACE"
c=$(edit src/storage/file_io.h 's/^  INT32 pageid;/  INT64 pageid;/')
run "$c"; expect "check: vendored structure changed" 2 "$rc" "DEFINITION CHANGED: fileio_page_reserved"
c=$(edit src/storage/storage_common.h 's/^  PAGE_HEAP,/  PAGE_NEW, PAGE_HEAP,/')
run "$c"; expect "check: vendored enum changed" 2 "$rc" "DEFINITION CHANGED: PAGE_TYPE"
c=$(edit src/storage/disk_manager.h 's/^\(#define DISK_STORAGE_FORMAT_REVISION\).*/\1 99/')
run "$c"; expect "check: storage format too new" 2 "$rc" "FORMAT MISMATCH"
c=$(edit src/storage/oos_file.hpp 's/struct oos_record_header/struct renamed_header/')
run "$c"; expect "check: definition gone" 3 "$rc" "definition not found upstream: oos_record_header"
c=$(edit src/storage/slotted_page.h -)
run "$c"; expect "check: file gone" 3 "$rc" "no src/storage/slotted_page.h"
rc=0; SRC="$E" BASE=0000000000000000000000000000000000000000 sh "$T/tools/update-headers.sh" --check > "$TMP/out" 2>&1 || rc=$?
expect "check: unknown baseline" 3 "$rc"
c=$(edit src/storage/slotted_page.h 's/Length of record/Record length/')
run "$c"; expect "check: comment inside a structure" 4 "$rc" "SOURCE CHANGED, no listed definition differs"
c=$(edit src/base/memory_alloc.h 's|^\( *(((offset) + (align) - 1) & ~((align) - 1))\)$|\1 // note|')
run "$c"; expect "check: // comment in a continued #define" 4 "$rc"
c=$(edit src/storage/slotted_page.h '/^typedef struct spage_slot/i static const char *const pattern = "/*";')
run "$c"; expect "check: comment mark inside a string" 4 "$rc"
c=$(edit src/base/memory_alloc.h 's/^#define MAX_ALIGNMENT .*/#define MAX_ALIGNMENT INT_ALIGNMENT/')
run "$c"; expect "check: alignment of the file tables changed" 2 "$rc" "DEFINITION CHANGED: MAX_ALIGNMENT"
c=$(edit src/storage/heap_file.c '$a int unrelated_function (void);')
run "$c"; expect "check: unrelated code" 4 "$rc"
c=$(edit src/base/error_code.h '$a #define ER_NEW -99999')
run "$c"; expect "check: vendored header, no disk definition" 4 "$rc"
git -C "$E" update-ref --no-deref HEAD "$BASE_SHA"
git -C "$E" read-tree "$BASE_SHA"
git -C "$E" ls-files VERSION include src/base src/compat src/storage src/thread src/transaction \
  | git -C "$E" checkout-index --stdin
sed -i 's/unsigned int record_length:14;/unsigned int record_length:15;/' "$E/src/storage/slotted_page.h"
rc=0; SRC="$E" sh "$T/tools/update-headers.sh" --check > "$TMP/out" 2>&1 || rc=$?
expect "check: uncommitted change on the baseline" 2 "$rc" "DEFINITION CHANGED: spage_slot"
sed '/^spage_slot /d' "$ROOT/tools/mirrored-defs.txt" > "$T/tools/mirrored-defs.txt"
run "$BASE_SHA"; expect "check: list misses a copy" 3 "$rc" "spage_slot"

[ "$FAIL" -eq 0 ] && echo "-> PASS" || { echo "-> FAIL"; exit 1; }
