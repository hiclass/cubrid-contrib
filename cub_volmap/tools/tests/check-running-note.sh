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
# check-running-note.sh - findings that a running server can cause by timing keep their exit
# code (2), and a note tells the reader to stop the server and check again.
#
# Usage: sh tools/tests/check-running-note.sh <db-dir of a stopped database>
#   The database is only copied; a small process that locks the copied _lgat plays the server.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
[ $# -ge 1 ] || { echo "usage: sh tools/tests/check-running-note.sh <db-dir>" >&2; exit 64; }
SRC=${1%/}; DB=$(basename "$SRC")
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-rnote.XXXXXX"); PID=""
trap '[ -z "$PID" ] || kill "$PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT
mkdir "$TMP/db"; cp -a "$SRC/." "$TMP/db/"
python3 -c 'import sys
p, a, b = sys.argv[1:]
s = open (p, "rb").read ()
open (p, "wb").write (s.replace (a.encode (), b.encode ()))' "$TMP/db/${DB}_vinf" "$SRC" "$TMP/db"
cat > "$TMP/srv.c" <<'C'
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
int main (void) {
  int fd = open (getenv ("LG"), O_RDWR); struct flock fl; memset (&fl, 0, sizeof fl); fl.l_type = F_WRLCK;
  if (fd < 0 || fcntl (fd, F_SETLK, &fl) != 0) return 3;
  close (open (getenv ("READY"), O_CREAT | O_WRONLY, 0644)); sleep (60); return 0; }
C
"${CC:-cc}" "$TMP/srv.c" -o "$TMP/srv"
cat > "$TMP/t.py" <<'PY'
import json, subprocess, sys
BIN, db, state, damaged = sys.argv[1:5]; pre = sys.argv[5:]
def run(*a): return subprocess.run([*pre, BIN, "--check", *a, db], capture_output=True, text=True)
r = run("--format=json"); j = json.loads(r.stdout); t = run()
notes = [n for n in j["notes"] if n["note"] == "findings_while_server_running"]
kinds = [f["finding"] for f in j["findings"]]
assert j["server"]["state"] == state, j["server"]
assert r.returncode == t.returncode == (2 if damaged == "yes" else 0), (r.returncode, t.returncode, kinds)
assert ("unknown_owner_sectors" in kinds) == (damaged == "yes"), kinds
want = damaged == "yes" and state != "not_running"
line = [l for l in t.stdout.split("\n") if "stop the server and check again" in l]
assert len(notes) == len(line) == int(want), (notes, line)
if want: assert notes[0]["server_state"] == state and "unknown_owner_sectors" in notes[0]["findings"], notes
print(f"  ok  damaged={damaged:3} state={state:20} exit={r.returncode} note={'yes' if want else 'no'}" + (f"\n      {line[0].strip()}" if want else ""))
PY
D="$TMP/db/${DB}_vinf"
serve() { rm -f "$TMP/ready"; LG="$TMP/db/${DB}_lgat" READY="$TMP/ready" python3 -c 'import os,sys; os.execv(sys.argv[1], ["cub_server", sys.argv[2]])' "$TMP/srv" "$DB" & PID=$!
  for _ in $(seq 200); do [ -e "$TMP/ready" ] && return; sleep 0.02; done; echo "-> FAIL (mock server)"; exit 1; }
unserve() { kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; PID=""; }
python3 "$TMP/t.py" "$BIN" "$D" not_running no
serve; UP=$("$BIN" --format=json "$D" | python3 -c 'import json,sys; print(json.load(sys.stdin)["server"]["state"])')
python3 "$TMP/t.py" "$BIN" "$D" "$UP" no; unserve
# Wipe one file header on volume 0: its sectors stay reserved but lose their owner.
python3 - "$BIN" "$D" "$TMP/db/$DB" <<'PY'
import json, subprocess, sys
j = json.loads(subprocess.run([sys.argv[1], "--format=json", sys.argv[2]], capture_output=True, text=True).stdout)
ps = j["volumes"][0]["iopagesize"]; f = [x["vfid"] for x in j["files"] if x["vfid"].startswith("0|")][-1]
with open(sys.argv[3], "r+b") as v: v.seek(int(f.split("|")[1]) * ps); v.write(bytes(ps))
PY
python3 "$TMP/t.py" "$BIN" "$D" not_running yes
serve; python3 "$TMP/t.py" "$BIN" "$D" "$UP" yes
if unshare -p -f --mount-proc true 2>/dev/null; then python3 "$TMP/t.py" "$BIN" "$D" unknown yes unshare -p -f --mount-proc
else echo "  SKIP  state=unknown (unshare not permitted)"; fi
unserve; echo "-> PASS"
