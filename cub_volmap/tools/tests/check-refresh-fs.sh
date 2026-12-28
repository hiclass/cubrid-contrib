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
# check-refresh-fs.sh - the refresh short-circuit is used only on verified local filesystems.
#
# Usage: sh tools/tests/check-refresh-fs.sh <db_vinf>     (offline DB; needs root to mount a ramfs)
#
# Copies the DB, then refreshes it three times on the temp directory's own filesystem, on a real
# ramfs (not on the list), and with a single volume on the ramfs. The mount lives in a private
# mount namespace and goes away with the script.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
[ -x "$BIN" ] || { echo "-> FAIL (no binary: $BIN)"; exit 1; }
VINF=${1:?usage: sh tools/tests/check-refresh-fs.sh <db_vinf>}
if [ "${VOLMAP_FS_NS:-}" != 1 ]; then
  if ! unshare -m true 2>/dev/null; then echo "-> SKIPPED (cannot create a mount namespace)"; exit 0; fi
  VOLMAP_FS_NS=1 BIN=$BIN exec unshare -m sh "$0" "$VINF"
fi
mount --make-rprivate / 2>/dev/null || true
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-fs.XXXXXX")
trap 'umount "$TMP/ram" 2>/dev/null || true; rm -rf "$TMP"' EXIT
mkdir "$TMP/loc" "$TMP/ram" "$TMP/mix"
if ! mount -t ramfs none "$TMP/ram" 2>/dev/null; then echo "-> SKIPPED (cannot mount a ramfs)"; exit 0; fi
SRC=$(cd "$(dirname "$VINF")" && pwd); DB=$(basename "$VINF" _vinf)
for f in "$SRC/$DB" "$SRC/$DB"_x[0-9]* "$SRC/${DB}_lgat" "$SRC/${DB}_vinf"; do
  [ -f "$f" ] || continue
  for d in loc ram; do command cp -p --sparse=always "$f" "$TMP/$d/"; done
done
command cp -p --sparse=always "$TMP/loc/"* "$TMP/mix/"
LAST=$(ls "$TMP/mix" | grep -E "^${DB}_x[0-9]+$" | tail -1); LAST=${LAST:-$DB}
rm "$TMP/mix/$LAST"; ln -s "$TMP/ram/$LAST" "$TMP/mix/$LAST"
bad=0
t() { # <name> <dir> <expected count of short-circuited refreshes> <expected count of "not on the list">
  VOLMAP_REFRESH_LOOPS=3 "$BIN" --plain "$TMP/$2/${DB}_vinf" 2>&1 >/dev/null | grep '^refresh ' > "$TMP/o" || true
  sc=$(grep -c 'nothing re-read' "$TMP/o" || true); nl=$(grep -c 'not on the verified local list' "$TMP/o" || true)
  if [ "$(wc -l < "$TMP/o")" -eq 3 ] && [ "$sc" -eq "$3" ] && [ "$nl" -eq "$4" ]; then
    echo "  ok     $1: $(tail -1 "$TMP/o" | sed 's/.*; //')"
  else echo "  FAIL   $1: short-circuited $sc (want $3), not on the list $nl (want $4)"; cat "$TMP/o"; bad=1; fi
}
t "$(stat -f -c %T "$TMP/loc")" loc 2 0
t "ramfs" ram 0 3
t "one volume on ramfs" mix 0 3
[ "$bad" = 0 ] || { echo "-> FAIL"; exit 1; }
echo "-> PASS"
