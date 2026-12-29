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
# check-stdout.sh - stdout handling: ANSI codes only on a terminal, exit 1 when a write fails.
#
# Usage: sh tools/tests/check-stdout.sh <db_vinf>
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
[ -x "$BIN" ] || { echo "-> FAIL (no binary: $BIN)"; exit 1; }
DB=${1:?usage: sh tools/tests/check-stdout.sh <db_vinf>}

python3 - "$BIN" "$DB" <<'PY'
import os, pty, re, subprocess, sys, tempfile
BIN, DB = sys.argv[1:3]
bad = 0

def on_pty(args):
    m, s = pty.openpty()
    p = subprocess.Popen([BIN] + args + [DB], stdin=subprocess.DEVNULL, stdout=s, stderr=subprocess.DEVNULL)
    os.close(s)
    out = b""
    while True:
        try:
            d = os.read(m, 65536)
        except OSError:
            break
        if not d:
            break
        out += d
    p.wait(); os.close(m)
    return out.replace(b"\r\n", b"\n")      # tty line discipline, not the tool

def to_file(args):
    with tempfile.TemporaryFile() as f:
        subprocess.run([BIN] + args + [DB], stdout=f, stderr=subprocess.DEVNULL)
        f.seek(0)
        return f.read()

def to_pipe(args):
    return subprocess.run([BIN] + args + [DB], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout

def ctrl(b):
    return sum(1 for c in b if (c < 32 and c != 10) or c == 127)

for name, args in (("(none)", []), ("--simple", ["--simple"]), ("--format=json", ["--format=json"])):
    for where, fn in (("terminal", on_pty), ("file", to_file), ("pipe", to_pipe)):
        out = fn(args)
        n = ctrl(out)
        want = name != "--format=json" and where == "terminal"
        ok = len(out) > 0 and (n > 0) == want
        bad += not ok
        print(f"  {'ok  ' if ok else 'FAIL'} {name:14s} {where:8s} control characters {n} ({'expected' if want else 'want 0'})")
DOTS = "\u283f\u283e\u2836\u2834\u2824\u2802"
def inner(l):                               # a line inside a volume frame, else ""
    return l[1:-1].strip() if l[:1] == "\u2502" and l[-1:] == "\u2502" else ""
def maps(b):
    t = re.sub(r"\x1b\[[0-9;]*m", "", b.decode("utf-8"))
    return [l for l in map(inner, t.split("\n")) if l and not set(l) - set(DOTS + "#?")]
want = maps(on_pty(["--simple", "-w", "80"]))
for where, fn in (("file", to_file), ("pipe", to_pipe)):
    out = fn(["--simple", "-w", "80"])
    lines = [inner(l) if l[:1] != "\u2502" else l[2:-2].rstrip() for l in out.decode("utf-8").split("\n")]
    same = len(want) > 0 and maps(out) == want
    rows = [(a, b) for a, b in zip(lines, lines[1:] + [""]) if a and not set(a) - set(DOTS + "#?")]
    lined = all(len(b) <= len(a) and all((g in DOTS[:5]) == (k.isalpha()) for g, k in zip(a, b.ljust(len(a))))
                for a, b in rows)
    bad += not same or not lined
    print(f"  {'ok  ' if same else 'FAIL'} --simple {where}: the {len(want)} map rows equal the terminal ones")
    print(f"  {'ok  ' if lined else 'FAIL'} --simple {where}: a kind letter below every allocated cell, none elsewhere")
def table(b):
    t = re.sub(r"\x1b\[[0-9;]*m", "", b.decode("utf-8"))
    return [l.split() for l in t[re.search(r"^ +MB  ", t, re.M).start():].split("\n") if l.strip(" \u2500")]     # rows without the rules
def lanes(b):
    t = re.sub(r"\x1b\[[0-9;]*m", "", b.decode("utf-8"))
    return [l for l in t.split("\n") if re.match(r"\u2502 [a-z/ ]{11}\u2502.*\u2502$", l)]
plain, simple = to_file(["-w", "80"]), to_file(["--simple", "-w", "80"])
term = on_pty(["-w", "80"])
sums = {}
for l in lanes(plain):                      # the figures of the lines add up to the table
    c = l.split("\u2502")
    if len(c) == 5 and c[1].strip() != "unreserved":
        n = [float(v.lstrip("<").replace("-", "0")) for v in c[3].split()]
        if n:                               # only the first line of a kind has figures
            sums["all"] = [a + b for a, b in zip(sums.get("all", [0, 0]), n)]
rows = table(plain)
tot = next(i for i, r in enumerate(rows) if r[0] == "total")
def last(r):
    return [float(x) for x in r if re.match(r"[0-9.]+$", x)][-1]
nline = sum(1 for l in lanes(plain) if l[:1] == "\u2502")
near = all(abs(a - b) <= 0.05 * nline + 0.05 for a, b in zip(sums["all"], (last(rows[tot + 1]), last(rows[tot][:-1]))))
head = [w for w in table(plain)[0][1:]]
order = ["meta", "cat/sys", "data", "oos/ovf", "index", "temp", "unknown", "reserved", "size"]
for what, ok in ((f"the {len(lanes(term))} kind lines in a file equal the terminal ones", len(lanes(term)) > 0 and lanes(plain) == lanes(term)),
                 ("--simple: the same table as the default output", table(simple) == table(plain)),
                 (f"allocated and reserved of the lines {sums['all'][0]:.1f} {sums['all'][1]:.1f} add up to the table", near),
                 ("table columns in order: " + " ".join(head), head == [w for w in order if w in head]
                  and head[0] == "meta" and head[-2:] == ["reserved", "size"])):
    bad += not ok
    print(f"  {'ok  ' if ok else 'FAIL'} {what}")
for name, args in (("--version", ["--version"]), ("--help", ["--help"]), ("(none)", [DB]), ("--format=json", ["--format=json", DB])):
    fd = "stderr" if name == "--help" else "stdout"        # usage goes to stderr
    for what, shell in (("/dev/full", "> /dev/full"), ("closed", ">&-"), ("/dev/null", "> /dev/null")):
        redir = ("2" if fd == "stderr" else "") + shell
        rc = subprocess.run(["sh", "-c", 'exec "$0" "$@" ' + redir, BIN] + args,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode
        want = 0 if what == "/dev/null" else 1
        bad += rc != want
        print(f"  {'ok  ' if rc == want else 'FAIL'} {name:14s} {fd} {what:9s} exit {rc} (want {want})")
sys.exit(1 if bad else 0)
PY
echo "-> PASS"
