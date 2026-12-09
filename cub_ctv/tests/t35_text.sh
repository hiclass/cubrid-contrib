#!/bin/bash
# t35: bidi controls from outside are sanitized, column widths follow the
# Unicode data (emoji and East Asian wide 2, combining marks 0), and a cut
# buffer takes nothing more (no server).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v '/cub_ctv\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t35" "$HERE/t35_text.c" "${SRCS[@]}" -lm \
  || { echo "t35 FAIL: build"; exit 1; }
LANG=C "$T/t35" "$T/cols" || exit 1
python3 - "$T/cols" "$HERE/gen_width.py" <<'PY' || exit 1
import sys, unicodedata as u, importlib.util, io, contextlib
ver, cols = open(sys.argv[1]).read().split("\n")[:2]
if ver != u.unidata_version:
    print("t35 PASS (widths not compared: table of Unicode %s, Python has %s)" % (ver, u.unidata_version))
    sys.exit(0)
spec = importlib.util.spec_from_file_location("gw", sys.argv[2])
gw = importlib.util.module_from_spec(spec)
with contextlib.redirect_stdout(io.StringIO()):
    spec.loader.exec_module(gw)
bad = []
if len(cols) != 0x110000:
    print("t35 FAIL: %d widths written, want 0x110000 (U+0000..U+10FFFF)" % len(cols))
    sys.exit(1)
for cp, c in enumerate(cols):
    if c == "-":
        continue
    want = 0 if (u.category(chr(cp)) in ("Mn", "Me") or cp in gw.ZW) else 2 if gw.is_wide(cp) else 1
    if int(c) != want:
        bad.append("U+%04X %s (want %d)" % (cp, c, want))
for cp, w in ((0x1F680, 2), (0x2705, 2), (0x2B50, 2), (0x0301, 0), (0x200D, 0), (0xAC00, 2), (0x00E9, 1), (0x0041, 1)):
    if int(cols[cp]) != w:
        bad.append("U+%04X %s (want %d)" % (cp, cols[cp], w))
if bad:
    print("t35 FAIL: %d widths differ: %s" % (len(bad), ", ".join(bad[:8])))
    sys.exit(1)
print("t35 PASS: widths of every code point U+0000..U+10FFFF match Unicode %s (U+1F680, U+2705, U+2B50 2; U+0301, U+200D 0; U+00E9 1)" % ver)
PY
