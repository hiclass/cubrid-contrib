#!/bin/bash
# t34: a DB user changed in place on a kept CAS connection (same slot, same
# client pid): the identity cache follows it the next window (A), and the
# window it happened in shows both users, not the new one as fact (B).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t A < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_tran\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/a" "$HERE/t34_ident_in_place.c" "${A[@]}" -lm \
  || { echo "t34 FAIL: build (A)"; exit 1; }
LANG=C timeout 60 "$T/a" || exit 1
mapfile -t B < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_sampler\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/b" "$HERE/t34_ident_switch.c" "${B[@]}" -lm \
  -Wl,--wrap=tran_identity_cached || { echo "t34 FAIL: build (B)"; exit 1; }
LANG=C "$T/b" record "$T/r.rec" || { echo "t34 FAIL: record"; exit 1; }
awk '/^F /{f++} f==2 && /^J 5 / {j2++} f==3 && /^J / {j3++} END {exit !(j2 == 1 && j3 == 0)}' "$T/r.rec" \
  || { echo "t34 FAIL: the window start's identity not kept once in frame 2 (or kept in frame 3)"; grep -n '^[FJ] ' "$T/r.rec"; exit 1; }
LANG=C "$T/b" replay "$T/r.rec" || exit 1
