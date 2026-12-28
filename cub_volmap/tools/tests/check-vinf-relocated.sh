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
# check-vinf-relocated.sh - verify relocated _vinf resolution (M3):
#   1. Both original and copy exist: opens copy (not original); -o protects both.
#   2. Original directory deleted: opens copy beside vinf, chain_notes records relocation, -o succeeds.
#   3. Cross-dir volume (addvoldb): missing vol 1 falls back to stored path with chain_notes.
#   4. Separated active log: missing _lgat falls back to stored path with chain_notes;
#      a running server holding that stored log is reported as running_unverified.
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
DB_DIR=${1:-/root/CUBRID-1150_3038/databases/lbvdb}
DB_NAME=$(basename "$DB_DIR")
CC=${CC:-cc}

[ -x "$BIN" ] || { echo "check-vinf-relocated: missing binary $BIN" >&2; exit 1; }
[ -f "$DB_DIR/${DB_NAME}_vinf" ] || { echo "check-vinf-relocated: missing $DB_DIR/${DB_NAME}_vinf" >&2; exit 1; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-m3.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "== M3 relocated _vinf checks (db=$DB_DIR) =="

# Build an isolated "original" DB so we never mutate DB_DIR.
ORIG="$TMP/orig"
COPY1="$TMP/copy1"
COPY2="$TMP/copy2"
COPY3="$TMP/copy3"
COPY4="$TMP/copy4"
mkdir -p "$ORIG" "$COPY1" "$COPY2" "$COPY3" "$COPY4"
cp -a "$DB_DIR/." "$ORIG/"
sed -i "s|$DB_DIR|$ORIG|g" "$ORIG/${DB_NAME}_vinf"

# --- Case 1: Both original and copy exist ---
cp -a "$ORIG/." "$COPY1/"
# Valid copy: volumes must resolve to COPY1, NOT ORIG; -o must refuse BOTH COPY1 and ORIG vol 0.
J1=$("$BIN" --plain --check --format=json "$COPY1/${DB_NAME}_vinf")
python3 - "$J1" "$COPY1" "$ORIG" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
copy1, orig = sys.argv[2], sys.argv[3]
assert j["volumes"], "no volumes opened"
for v in j["volumes"]:
    assert v["path"].startswith(copy1 + "/"), f"expected copy path under {copy1}, got {v['path']}"
notes = "\n".join(j.get("chain_notes", []))
assert "vinf relocated:" in notes, f"missing relocation note: {j.get('chain_notes')}"
assert orig in notes and copy1 in notes, f"relocation note missing dirs: {notes}"
assert j["findings"] == [], f"unexpected findings: {j['findings']}"
print("  ok  1a: valid copy opens copy volumes and logs 'vinf relocated:'")
PY

set +e
"$BIN" --plain -o "$COPY1/$DB_NAME" "$COPY1/${DB_NAME}_vinf" >/dev/null 2>"$TMP/c1_copy.err"
RC_C1_COPY=$?
"$BIN" --plain -o "$ORIG/$DB_NAME" "$COPY1/${DB_NAME}_vinf" >/dev/null 2>"$TMP/c1_orig.err"
RC_C1_ORIG=$?
set -e
[ "$RC_C1_COPY" -ne 0 ] || { echo "FAIL 1b: -o allowed overwriting copy vol 0" >&2; exit 1; }
[ "$RC_C1_ORIG" -ne 0 ] || { echo "FAIL 1c: -o allowed overwriting original vol 0" >&2; exit 1; }
echo "  ok  1b/1c: -o refuses overwriting both copy (rc=$RC_C1_COPY) and original (rc=$RC_C1_ORIG)"

# Corrupt vol 0 page 0 in COPY1 -> MUST report damaged copy, NOT silently open ORIG.
cp "$COPY1/$DB_NAME" "$TMP/saved_v0"
dd if=/dev/zero of="$COPY1/$DB_NAME" bs=16384 count=1 conv=notrunc status=none
set +e
J1D=$("$BIN" --plain --check --format=json "$COPY1/${DB_NAME}_vinf" 2>"$TMP/c1_dmg.err")
RC_C1D=$?
set -e
mv "$TMP/saved_v0" "$COPY1/$DB_NAME"
python3 - "$J1D" "$COPY1" "$RC_C1D" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
copy1, rc = sys.argv[2], int(sys.argv[3])
assert rc == 2, f"expected rc=2 for damaged copy vol0, got {rc}"
sk = [s for s in j["skipped_volumes"] if s["listed_volid"] == 0]
assert sk and sk[0]["path"].startswith(copy1 + "/"), f"expected vol0 skipped from copy: {j['skipped_volumes']}"
assert any(f.get("finding") == "volume_header_damaged" for f in j["findings"]), f"missing volume_header_damaged: {j['findings']}"
print("  ok  1d: damaged copy vol 0 is reported damaged (not masked by original)")
PY

# --- Case 2: Original directory deleted (offline backup scenario) ---
cp -a "$ORIG/." "$COPY2/"
sed -i "s|$ORIG|$TMP/deleted_orig_dir|g" "$COPY2/${DB_NAME}_vinf"
set +e
"$BIN" --plain --check --format=json -o "$TMP/c2_report.json" "$COPY2/${DB_NAME}_vinf" 2>"$TMP/c2.err"
RC2=$?
set -e
[ "$RC2" -eq 0 ] || { echo "FAIL 2: expected rc=0, got $RC2 (stderr=$(cat "$TMP/c2.err"))" >&2; exit 1; }
python3 - "$TMP/c2_report.json" "$COPY2" "$TMP/deleted_orig_dir" <<'PY'
import json, sys
j = json.load(open(sys.argv[1]))
copy2, gone = sys.argv[2], sys.argv[3]
assert j["volumes"] and all(v["path"].startswith(copy2 + "/") for v in j["volumes"]), j["volumes"]
assert any(f"vinf relocated: {gone} -> {copy2}" in n for n in j["chain_notes"]), j["chain_notes"]
assert j["findings"] == [], j["findings"]
print("  ok  2: deleted original dir -> copy opened (rc=0), -o succeeded, chain_notes recorded")
PY

# --- Case 3: Cross-dir volume (addvoldb: vol 1 left in ORIG, not copied to COPY3) ---
cp -a "$ORIG/." "$COPY3/"
rm -f "$COPY3/${DB_NAME}_x001"
set +e
J3=$("$BIN" --plain --check --format=json "$COPY3/${DB_NAME}_vinf" 2>"$TMP/c3.err")
RC3=$?
set -e
[ "$RC3" -eq 0 ] || { echo "FAIL 3: expected rc=0, got $RC3 (stderr=$(cat "$TMP/c3.err"))" >&2; exit 1; }
python3 - "$J3" "$COPY3" "$ORIG" "$DB_NAME" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
copy3, orig, db = sys.argv[2], sys.argv[3], sys.argv[4]
by_id = {v["volid"]: v["path"] for v in j["volumes"]}
assert by_id[0] == f"{copy3}/{db}", by_id
assert by_id[1] == f"{orig}/{db}_x001", by_id
notes = "\n".join(j["chain_notes"])
assert f"vol 1 opened from stored path {orig}/{db}_x001" in notes, notes
assert j["findings"] == [], j["findings"]
print("  ok  3: cross-dir vol 1 falls back to stored path with chain_notes (rc=0)")
PY

# --- Case 4: Separated active log (_lgat only in ORIG, locked by dummy cub_server) ---
cat > "$TMP/lock_srv.c" <<'EOF'
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main (void) {
  const char *p = getenv ("LOCK_TARGET");
  const char *r = getenv ("LOCK_READY");
  int fd = open (p, O_RDWR);
  if (fd < 0) return 2;
  struct flock fl;
  memset (&fl, 0, sizeof (fl));
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  if (fcntl (fd, F_SETLK, &fl) != 0) return 3;
  int rfd = open (r, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (rfd >= 0) { (void)!write (rfd, "1", 1); close (rfd); }
  sleep (30);
  return 0;
}
EOF
"$CC" -O1 "$TMP/lock_srv.c" -o "$TMP/lock_srv"

cp -a "$ORIG/." "$COPY4/"
rm -f "$COPY4/${DB_NAME}_lgat"
READY="$TMP/c4.ready"
LOCK_TARGET="$ORIG/${DB_NAME}_lgat" LOCK_READY="$READY" \
  python3 -c '
import os, subprocess, sys, time
exe, db, ready = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen([exe, db], executable=exe)
for _ in range(100):
    if os.path.exists(ready): break
    time.sleep(0.02)
print(p.pid)
' "$TMP/lock_srv" "$DB_NAME" "$READY" > "$TMP/c4.pid"
SRV_PID=$(cat "$TMP/c4.pid")
# Ensure dummy server is cleaned up on exit too
trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
# Rename argv0 to cub_server for ProcessMonitor matching
kill "$SRV_PID" 2>/dev/null || true
rm -f "$READY"
LOCK_TARGET="$ORIG/${DB_NAME}_lgat" LOCK_READY="$READY" \
  python3 -c '
import os, subprocess, sys, time
exe, db, ready = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen(["cub_server", db], executable=exe)
for _ in range(100):
    if os.path.exists(ready): break
    time.sleep(0.02)
print(p.pid)
' "$TMP/lock_srv" "$DB_NAME" "$READY" > "$TMP/c4.pid"
SRV_PID=$(cat "$TMP/c4.pid")
sleep 0.1

set +e
J4=$("$BIN" --plain --check --format=json "$COPY4/${DB_NAME}_vinf" 2>"$TMP/c4.err")
RC4=$?
set -e
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
trap 'rm -rf "$TMP"' EXIT

[ "$RC4" -eq 0 ] || { echo "FAIL 4: expected rc=0, got $RC4 (stderr=$(cat "$TMP/c4.err"))" >&2; exit 1; }
python3 - "$J4" "$ORIG" "$DB_NAME" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
orig, db = sys.argv[2], sys.argv[3]
notes = "\n".join(j["chain_notes"])
assert f"active log opened from stored path {orig}/{db}_lgat" in notes, notes
srv = j.get("server", {})
assert srv.get("state") == "running_unverified", f"expected running_unverified, got {srv}"
assert "stored path" in (srv.get("state_detail") or ""), f"unexpected state_detail: {srv}"
print("  ok  4: separated _lgat falls back to stored path, server.state=running_unverified")
PY

echo "-> PASS"
