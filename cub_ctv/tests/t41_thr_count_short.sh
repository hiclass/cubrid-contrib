#!/bin/bash
# t41: a thread entry count taken short at boot: threads past it are not
# known (no slot, chain cut, no OS tid), never shown as another thread, and
# nothing is read past the counted buffers (no server; reads itself).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_thr\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t41" "$HERE/t41_thr_count_short.c" "${SRCS[@]}" -lm \
  || { echo "t41 FAIL: build"; exit 1; }
LANG=C timeout 30 "$T/t41" || exit 1
