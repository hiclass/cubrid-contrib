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
# check-readonly.sh - the tool never opens a file for writing.
#   1. source: no write-mode open, create, truncate, rename or unlink call in src/
#   2. strace: the main batch runs and one interactive session open nothing for
#      writing; the terminal device is the only exception (interactive mode)
#
# Usage: sh tools/check-readonly.sh [db_vinf]
#   Without a database only the source check runs.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}

echo "== source =="
if grep -rnE 'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND|O_TMPFILE|ofstream|std::fstream|freopen *\(|\b(creat|mkstemp|rename|renameat|unlink|unlinkat|remove|truncate|ftruncate|mkdir) *\(|fopen *\([^;]*, *"[^"]*[wa+][^"]*"' "$ROOT/src" --include='*.cpp' --include='*.hpp' \
   | grep -vE '^[^:]*:[0-9]+:[[:space:]]*(/\*|\*|//)'; then
  echo "-> FAIL (write-capable call in src/)"; exit 1
fi
echo "  ok  no write-capable call"

DB=${1:-}
[ -n "$DB" ] || { echo "== strace: SKIPPED (no database given) =="; echo "-> PASS (source check only)"; exit 0; }
[ -x "$BIN" ] || { echo "-> FAIL (no binary: $BIN)"; exit 1; }
if ! command -v strace >/dev/null 2>&1 || ! strace -o /dev/null true 2>/dev/null; then
  echo "== strace: SKIPPED (strace is missing or not permitted here) =="; echo "-> PASS (source check only)"; exit 0
fi

echo "== strace =="
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-ro.XXXXXX"); trap 'rm -rf "$TMP"' EXIT
python3 - "$BIN" "$DB" "$TMP" <<'PY'
import json, os, pty, re, select, struct, subprocess, sys, time
BIN, DB, TMP = sys.argv[1:4]
CALLS = ("?open,openat,?openat2,?creat,?truncate,ftruncate,?rename,?renameat,?renameat2,?unlink,unlinkat,"
         "?mkdir,mkdirat,?link,linkat,?symlink,symlinkat,?mknod,mknodat,?chmod,fchmod,fchmodat,?chown,fchown,fchownat,"
         "?utime,?utimes,utimensat,fallocate")
bad = 0

def judge(name, log, tty_ok):
    global bad
    opens, wr, tty = 0, [], 0
    for l in open(log, errors="replace"):
        m = re.search(r"\b(\w+)\((.*)", l)
        if not m:
            continue
        call, rest = m.groups()
        if call.startswith("open"):
            opens += 1
            if re.search(r"O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND", rest):
                if tty_ok and re.search(r'"/dev/(tty|pts/\d+)"', rest):
                    tty += 1
                else:
                    wr.append(l.strip())
        elif "resumed>" not in l:
            wr.append(l.strip())
    ok = opens > 0 and not wr
    bad += not ok
    extra = f", terminal device {tty}" if tty_ok else ""
    print(f"  {'ok  ' if ok else 'FAIL'}  {name}: {opens} opens, {len(wr)} for writing{extra}")
    for w in wr[:5]:
        print("        " + w[:200])

j = json.loads(subprocess.run([BIN, "--format=json", DB], capture_output=True, text=True).stdout)
pages = [int(f["vfid"].split("|")[1]) for f in j["files"] if f["vfid"].startswith("0|")][:4]
label = os.path.basename(DB)
label = label[:-5] if label.endswith("_vinf") else label
snap = TMP + "/snap.bcb"
with open(snap, "wb") as f:
    f.write(struct.pack("<8sIIqqiiiiQQQQ32s", b"CBCBMAP1", 1, 32, 0, 0, 100, len(pages), 0, j["volumes"][0]["iopagesize"],
                        0, 0, 0, (1 << 64) - 1, label.encode()))
    for p in pages:
        f.write(struct.pack("<hhiIiQQ", 0, 1, p, 0, 1, 0, 0))

r = subprocess.run([BIN, "-B", snap, DB], capture_output=True, text=True)
if "  bufmap: " not in r.stdout:
    bad += 1
    print("  FAIL  -B: the snapshot was not used: " + r.stderr[-200:])

for i, a in enumerate(([], ["--format=json"], ["--check"], ["--deep"], ["-m"], ["-B", snap])):
    log = f"{TMP}/{i}.log"
    r = subprocess.run(["strace", "-f", "-o", log, "-e", "trace=" + CALLS, BIN] + a + [DB], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if r.returncode not in (0, 2, 3):
        bad += 1
        print(f"  FAIL  {(a or ['batch map'])[0]}: exit {r.returncode} {r.stderr[-200:]}")
    judge(a[0] if a else "batch map", log, False)

log = TMP + "/i.log"
pid, fd = pty.fork()
if pid == 0:
    os.environ["TERM"] = "xterm-256color"
    os.execvp("strace", ["strace", "-f", "-o", log, "-e", "trace=" + CALLS, BIN, "-i", "-m", "-B", snap, DB])
def drain(sec):
    end = time.time() + sec
    while time.time() < end:
        if select.select([fd], [], [], 0.1)[0]:
            try:
                os.read(fd, 65536)
            except OSError:
                return
drain(2)
for k in (b" ", b"\x1b", b"f", b"f", b"r", b"a"):      # drill down, file view, refresh, auto-refresh
    os.write(fd, k); drain(0.7)
os.write(fd, b"q"); drain(1)
os.write(fd, b"q")
for _ in range(50):
    p, st = os.waitpid(pid, os.WNOHANG)
    if p:
        break
    drain(0.2)
else:
    os.kill(pid, 15); os.waitpid(pid, 0); st = 1
if st != 0:
    bad += 1
    print(f"  FAIL  -i: did not quit cleanly (status {st})")
judge("-i", log, True)
sys.exit(1 if bad else 0)
PY
echo "-> PASS"
