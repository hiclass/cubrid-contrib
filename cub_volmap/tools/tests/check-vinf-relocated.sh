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
# check-vinf-relocated.sh - a relocated copy never crosses over to the original (M3), and the
# server is judged by the files that were opened, not by name or stored path:
#   1. original and copy exist: the copy is opened, and its damage is not hidden by the original
#   2. original directory gone: the copy is opened
#   3. a volume missing beside the copy (addvoldb in another directory): skipped, exit 3 (2 with findings)
#   4. active log missing beside the copy: noted, the original's server is not attributed
#   5. original running or stopped, copy with its own _lgat: not_running
#   6. temp_volume_path of cubrid.conf is not used for a copy
#   7. volume files only, opened directly; volume header path not usable
#   8. a database at its own location is not taken for a copy (symbolic link, bind mount)
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
[ $# -ge 1 ] || { echo "usage: sh tools/tests/check-vinf-relocated.sh <db-dir>" >&2; exit 64; }
DB_DIR=${1%/}
DB_NAME=$(basename "$DB_DIR")
CC=${CC:-cc}

[ -x "$BIN" ] || { echo "check-vinf-relocated: missing binary $BIN" >&2; exit 1; }
[ -f "$DB_DIR/${DB_NAME}_vinf" ] || { echo "check-vinf-relocated: missing $DB_DIR/${DB_NAME}_vinf" >&2; exit 1; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-m3.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "== M3 relocated _vinf checks (db=$DB_DIR) =="

# replace_path <file> <from> <to>: literal, any character may be in a path
replace_path() {
  python3 -c 'import sys
p, a, b = sys.argv[1:]
s = open (p, "rb").read ()
open (p, "wb").write (s.replace (a.encode (), b.encode ()))' "$1" "$2" "$3"
}

# Build an isolated "original" DB so we never mutate DB_DIR.
ORIG="$TMP/orig"
COPY1="$TMP/copy1"
COPY2="$TMP/copy2"
COPY3="$TMP/copy3"
COPY4="$TMP/copy4"
mkdir -p "$ORIG" "$COPY1" "$COPY2" "$COPY3" "$COPY4"
cp -a "$DB_DIR/." "$ORIG/"
replace_path "$ORIG/${DB_NAME}_vinf" "$DB_DIR" "$ORIG"

# --- Case 1: Both original and copy exist ---
cp -a "$ORIG/." "$COPY1/"
# Valid copy: volumes must resolve to COPY1, NOT ORIG.
J1=$("$BIN" --check --format=json "$COPY1/${DB_NAME}_vinf")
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

# Corrupt vol 0 page 0 in COPY1 -> MUST report damaged copy, NOT silently open ORIG.
cp "$COPY1/$DB_NAME" "$TMP/saved_v0"
dd if=/dev/zero of="$COPY1/$DB_NAME" bs=16384 count=1 conv=notrunc status=none
set +e
J1D=$("$BIN" --check --format=json "$COPY1/${DB_NAME}_vinf" 2>"$TMP/c1_dmg.err")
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
replace_path "$COPY2/${DB_NAME}_vinf" "$ORIG" "$TMP/deleted_orig_dir"
set +e
"$BIN" --check --format=json "$COPY2/${DB_NAME}_vinf" >"$TMP/c2_report.json" 2>"$TMP/c2.err"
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
print("  ok  2: deleted original dir -> copy opened (rc=0), chain_notes recorded")
PY

# --- Case 3: vol 1 lives in another directory; only the main directory is copied ---
XDIR="$TMP/xdir"; ORIG3="$TMP/orig3"
mkdir -p "$XDIR" "$ORIG3"
cp -a "$ORIG/." "$ORIG3/"
mv "$ORIG3/${DB_NAME}_x001" "$XDIR/"
replace_path "$ORIG3/${DB_NAME}_vinf" "$ORIG/${DB_NAME}_x001" "$XDIR/${DB_NAME}_x001"
replace_path "$ORIG3/${DB_NAME}_vinf" "$ORIG/" "$ORIG3/"
cp -a "$ORIG3/." "$COPY3/"
python3 - "$BIN" "$ORIG3" "$COPY3" "$XDIR" "$DB_NAME" <<'PY'
import json, subprocess, sys
BIN, orig, copy, xdir, db = sys.argv[1:6]
def run(arg):
    p = subprocess.run([BIN, "--check", "--format=json", arg], capture_output=True, text=True)
    return p.returncode, json.loads(p.stdout)
x1 = f"{xdir}/{db}_x001"
rc, j = run(f"{orig}/{db}_vinf")
assert rc == 0 and x1 in [v["path"] for v in j["volumes"]], f"original: rc={rc} {j['skipped_volumes']}"
assert not any("relocated" in n for n in j["chain_notes"]), j["chain_notes"]
rc, j = run(f"{copy}/{db}_vinf")
# sectors on vol 0 whose file header is on the missing volume have no known owner: a finding, exit 2
found = {f["finding"] for f in j["findings"]}
assert found <= {"unknown_owner_sectors"} and rc == (2 if found else 3), f"copy without vol 1: rc={rc} {j['findings']}"
assert all(v["path"].startswith(copy + "/") for v in j["volumes"]), j["volumes"]
assert [s["listed_volid"] for s in j["skipped_volumes"]] == [1], j["skipped_volumes"]
assert any("vol 1 not found beside vinf" in n and x1 in n for n in j["chain_notes"]), j["chain_notes"]
print(f"  ok  3: vol 1 not copied -> skipped and noted, rc={rc}; the original with a cross-directory volume opens whole")
PY

# --- Case 4: _lgat only in ORIG, held by a dummy cub_server ---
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
  if (getenv ("LOCK_NONE") == NULL) {
    struct flock fl;
    memset (&fl, 0, sizeof (fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    if (fcntl (fd, F_SETLK, &fl) != 0) return 3;
  }
  int rfd = open (r, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (rfd >= 0) { (void)!write (rfd, "1", 1); close (rfd); }
  sleep (30);
  return 0;
}
EOF
"$CC" -O1 "$TMP/lock_srv.c" -o "$TMP/lock_srv"

start_srv() {  # $1 = lock target, $2 = ready file, $3 = pid file, $4 = "lock" | "open"
  rm -f "$2"
  if [ "$4" = open ]; then export LOCK_NONE=1; else unset LOCK_NONE; fi
  LOCK_TARGET="$1" LOCK_READY="$2" python3 -c '
import os, subprocess, sys, time
exe, db, ready = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen(["cub_server", db], executable=exe)
for _ in range(100):
    if os.path.exists(ready): break
    time.sleep(0.02)
print(p.pid)
' "$TMP/lock_srv" "$DB_NAME" "$2" > "$3"
  unset LOCK_NONE
  sleep 0.1
}

cp -a "$ORIG/." "$COPY4/"
rm -f "$COPY4/${DB_NAME}_lgat"
for MODE in lock open; do
  start_srv "$ORIG/${DB_NAME}_lgat" "$TMP/c4.ready" "$TMP/c4.pid" $MODE
  SRV_PID=$(cat "$TMP/c4.pid")
  trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
  RC4=0; J4=$("$BIN" --check --format=json "$COPY4/${DB_NAME}_vinf" 2>"$TMP/c4.err") || RC4=$?
  kill "$SRV_PID" 2>/dev/null || true
  python3 - "$J4" "$RC4" "$COPY4" "$DB_NAME" "$MODE" <<'PY'
import json, sys
j, rc, copy, db, mode = json.loads(sys.argv[1]), int(sys.argv[2]), *sys.argv[3:6]
srv = j["server"]
assert rc == 0, f"expected rc=0, got {rc}"
assert f"active log not found: {copy}/{db}_lgat" in j["chain_notes"], j["chain_notes"]
assert srv["state"] == "not_running" and not srv["pid"] and srv["log_lock_pid"] == -1, f"original's server attributed to the copy: {srv}"
print(f"  ok  4: no _lgat beside the copy, original's server up ({mode}) -> chain note, not_running, no pid")
PY
done
trap 'rm -rf "$TMP"' EXIT

# --- Case 5: original locked (running) and the copy HAS its own _lgat beside it ---
COPY5="$TMP/copy5"
mkdir -p "$COPY5"
cp -a "$ORIG/." "$COPY5/"
start_srv "$ORIG/${DB_NAME}_lgat" "$TMP/c5.ready" "$TMP/c5.pid" lock
SRV_PID=$(cat "$TMP/c5.pid")
trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
set +e
J5=$("$BIN" --check --format=json "$COPY5/${DB_NAME}_vinf" 2>"$TMP/c5.err")
RC5=$?
set -e
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
[ "$RC5" -eq 0 ] || { echo "FAIL 5a: expected rc=0, got $RC5 (stderr=$(cat "$TMP/c5.err"))" >&2; exit 1; }
python3 - "$J5" "$SRV_PID" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
srv = j.get("server", {})
assert srv.get("state") == "not_running", f"copy with its own unlocked _lgat must be not_running, got {srv}"
assert not srv.get("pid") and srv.get("log_lock_pid") == 0, f"original's lock holder leaked into the copy: {srv}"
assert not any("active log" in n for n in j["chain_notes"]), j["chain_notes"]
print("  ok  5a: original locked + _lgat beside the copy -> not_running, log_lock_pid=0, no pid")
PY

# 5b: original running with file_lock=no (holds _lgat open, no fcntl lock): fd/inode match
# must be against the copy's _lgat, so the copy still reads not_running.
start_srv "$ORIG/${DB_NAME}_lgat" "$TMP/c5b.ready" "$TMP/c5b.pid" open
SRV_PID=$(cat "$TMP/c5b.pid")
trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
set +e
J5B=$("$BIN" --check --format=json "$COPY5/${DB_NAME}_vinf" 2>"$TMP/c5b.err")
RC5B=$?
set -e
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
[ "$RC5B" -eq 0 ] || { echo "FAIL 5b: expected rc=0, got $RC5B" >&2; exit 1; }
python3 - "$J5B" <<'PY'
import json, sys
srv = json.loads(sys.argv[1]).get("server", {})
assert srv.get("state") == "not_running" and not srv.get("pid"), f"file_lock=no original leaked into the copy: {srv}"
print("  ok  5b: original open without lock (file_lock=no) + _lgat beside the copy -> not_running")
PY

# 5c: original stopped (no lock holder) and _lgat beside the copy.
J5C=$("$BIN" --check --format=json "$COPY5/${DB_NAME}_vinf")
python3 - "$J5C" <<'PY'
import json, sys
srv = json.loads(sys.argv[1]).get("server", {})
assert srv.get("state") == "not_running" and srv.get("log_lock_pid") == 0, srv
print("  ok  5c: original stopped + _lgat beside the copy -> not_running")
PY
# 5d: relocated copy whose _lgat exists nowhere (stored dir gone too) while a same-name
# cub_server runs: no log to test against, so it must not be attributed.
COPY5D="$TMP/copy5d"
mkdir -p "$COPY5D"
cp -a "$ORIG/." "$COPY5D/"
rm -f "$COPY5D/${DB_NAME}_lgat"
replace_path "$COPY5D/${DB_NAME}_vinf" "$ORIG" "$TMP/gone"
start_srv "$ORIG/${DB_NAME}_lgat" "$TMP/c5d.ready" "$TMP/c5d.pid" lock
SRV_PID=$(cat "$TMP/c5d.pid")
trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
set +e
J5D=$("$BIN" --check --format=json "$COPY5D/${DB_NAME}_vinf" 2>"$TMP/c5d.err")
RC5D=$?
set -e
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
trap 'rm -rf "$TMP"' EXIT
[ "$RC5D" -eq 0 ] || { echo "FAIL 5d: expected rc=0, got $RC5D ($(cat "$TMP/c5d.err"))" >&2; exit 1; }
python3 - "$J5D" <<'PY'
import json, sys
j = json.loads(sys.argv[1])
srv = j.get("server", {})
assert any(n.startswith("active log not found: ") for n in j["chain_notes"]), f"missing _lgat not reported: {j['chain_notes']}"
assert srv.get("state") == "not_running" and not srv.get("pid") and srv.get("log_lock_pid") == -1, f"same-name server attributed to a copy with no active log: {srv}"
print("  ok  5d: relocated copy with no _lgat anywhere + same-name cub_server -> chain note, not_running, no pid")
PY

# --- Case 6: temp_volume_path from cubrid.conf belongs to the original, not to the copy ---
OTMP="$TMP/orig_temp"
mkdir -p "$OTMP"
dd if=/dev/zero of="$OTMP/${DB_NAME}_t32766" bs=16384 count=1 status=none
printf '[common]\ntemp_volume_path=%s\n' "$OTMP" > "$TMP/cubrid.conf"
python3 - "$BIN" "$TMP/cubrid.conf" "$OTMP" "$ORIG" "$COPY1" "$DB_NAME" <<'PY'
import json, os, subprocess, sys
BIN, conf, otmp, orig, copy, db = sys.argv[1:7]
env = dict(os.environ, CUBRID_CONF_FILE=conf)
def run(*a):
    p = subprocess.run([BIN, "--format=json", *a], capture_output=True, text=True, env=env)
    return p.returncode, json.loads(p.stdout)
def uses(j):
    return any(x["path"].startswith(otmp + "/") for x in j["volumes"] + j["skipped_volumes"])
note = "temp_volume_path of the original not used: " + otmp
rc, j = run(f"{orig}/{db}_vinf")
assert uses(j) and note not in j["chain_notes"], f"original must use temp_volume_path: {j['skipped_volumes']}"
for what, arg in (("vinf", f"{copy}/{db}_vinf"), ("volume file", f"{copy}/{db}")):
    rc, j = run(arg)
    assert not uses(j), f"copy opened by {what} scanned the original's temp directory: {j['skipped_volumes']}"
    assert rc == 0 and note in j["chain_notes"], f"{what}: rc={rc} {j['chain_notes']}"
rc, j = run("--temp-path", otmp, f"{copy}/{db}_vinf")
assert uses(j) and note not in j["chain_notes"], "--temp-path must be honoured on a copy"
print("  ok  6: conf temp_volume_path ignored (and noted) on a copy, kept for the original; --temp-path honoured")
PY

# --- Case 7: volume files only, opened directly; and a header path that cannot be used ---
COPY7="$TMP/copy7"; COPY7B="$TMP/copy7b"
mkdir -p "$COPY7" "$COPY7B"
for d in "$COPY7" "$COPY7B"; do cp -a "$ORIG/$DB_NAME" "$ORIG/${DB_NAME}"_x[0-9]* "$d/"; done
python3 - "$COPY7B/$DB_NAME" <<'PY'
import re, sys
f = open(sys.argv[1], "r+b"); pg = f.read(4096)
f.seek(re.search(rb"(?<![ -~])/[ -~]{4,}", pg).start()); f.write(b"X")  # own path no longer absolute
PY
start_srv "$ORIG/${DB_NAME}_lgat" "$TMP/c7.ready" "$TMP/c7.pid" lock
SRV_PID=$(cat "$TMP/c7.pid")
trap 'kill "$SRV_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
python3 - "$BIN" "$COPY7" "$COPY7B" "$DB_NAME" <<'PY'
import json, subprocess, sys
BIN, c7, c7b, db = sys.argv[1:5]
for d, want in ((c7, "volume relocated: "), (c7b, "volume header path not usable: ")):
    p = subprocess.run([BIN, "--check", "--format=json", f"{d}/{db}"], capture_output=True, text=True)
    j = json.loads(p.stdout); srv = j["server"]
    assert p.returncode == 0 and all(v["path"].startswith(d + "/") for v in j["volumes"]), (p.returncode, j["volumes"])
    assert any(n.startswith(want) for n in j["chain_notes"]), j["chain_notes"]
    assert any(n.startswith("active log not found: ") for n in j["chain_notes"]), j["chain_notes"]
    assert srv["state"] == "not_running" and not srv["pid"], f"original's server attributed to volume files: {srv}"
    print(f"  ok  7: volume files only, '{want.strip()}' -> own volumes, not_running, no pid")
PY
kill "$SRV_PID" 2>/dev/null || true
trap 'rm -rf "$TMP"' EXIT

# --- Case 8: not a copy. By volume file this needs DB_DIR to be where the database was created ---
ln -s "$ORIG" "$TMP/lnk"
ln -s "$DB_DIR" "$TMP/lnkdb"
mkdir "$TMP/bind"
python3 - "$BIN" "$ORIG" "$DB_DIR" "$TMP" "$DB_NAME" <<'PY'
import json, subprocess, sys
BIN, orig, dbdir, tmp, db = sys.argv[1:6]
def moved(arg, *pre):
    p = subprocess.run([*pre, BIN, "--format=json", arg], capture_output=True, text=True)
    return [n for n in json.loads(p.stdout)["chain_notes"] if "relocated" in n or "not usable" in n]
def bound(src, name):
    return ["unshare", "-m", "sh", "-c", 'mount --bind "$1" "$2" && shift 2 && exec "$@"', "sh", src, tmp + "/bind"]
can_bind = subprocess.run([*bound(orig, db), "true"], capture_output=True).returncode == 0
def check(what, src, link, leaf):
    assert not moved(f"{src}/{leaf}"), f"{what}: taken for a copy"
    assert not moved(f"{link}/{leaf}"), f"{what} through a symbolic link: taken for a copy"
    if can_bind:
        assert not moved(f"{tmp}/bind/{leaf}", *bound(src, db)), f"{what} through a bind mount: taken for a copy"
    print(f"  ok  8: {what}: plain path, symbolic link{', bind mount' if can_bind else ' (bind mount SKIPPED: not permitted)'} -> not relocated")
check("_vinf", orig, tmp + "/lnk", db + "_vinf")
if moved(f"{dbdir}/{db}"):
    print("  SKIP  8: volume file: the volume header does not name the given directory (database was moved)")
else:
    check("volume file", dbdir, tmp + "/lnkdb", db)
PY

# --- Case 9: vol 1 already names the directory of the copy, vol 0 still names the original's ---
D9="$TMP/m"
mkdir "$D9"
cp --sparse=always "$DB_DIR/$DB_NAME" "$DB_DIR/${DB_NAME}_x001" "$D9/"
python3 - "$BIN" "$D9" "$DB_NAME" <<'PY'
import json, re, subprocess, sys
BIN, d, db = sys.argv[1:4]
new = f"{d}/{db}_x001".encode()
with open(new, "r+b") as f:
    b = f.read(4096)
    m = re.search(rb"/[^\0]*/" + re.escape(db.encode()) + rb"_x001\0", b)
    if not m or len(new) >= m.end() - m.start():
        print("  SKIP  9: the copy's path does not fit in the header"); sys.exit(0)
    f.seek(m.start()); f.write(new + b"\0")
j = json.loads(subprocess.run([BIN, "--format=json", new.decode()], capture_output=True, text=True).stdout)
out = [v["path"] for v in j["volumes"] if not v["path"].startswith(d + "/")]
assert not out, f"volumes of the original opened: {out}"
assert any(n.startswith("volume relocated: ") for n in j["chain_notes"]), j["chain_notes"]
print("  ok  9: vol 1 names the copy's directory, vol 0 the original's -> own volumes only")
PY

# --- Case 10: the bare database name inside an unregistered copy ---
command cp -f "$DB_DIR/${DB_NAME}_vinf" "$D9/"
(cd "$D9" && env -u CUBRID -u CUBRID_DATABASES "$BIN" --format=json "$DB_NAME" > "$TMP/c10" 2>"$TMP/c10.err") || true
# volumes that were not copied are skipped, so only the output tells
grep -q '"volid": 0' "$TMP/c10" || { echo "  FAIL  10: $(head -n 1 "$TMP/c10.err")"; exit 1; }
echo "  ok  10: bare name in an unregistered copy opens its _vinf"

echo "-> PASS"
