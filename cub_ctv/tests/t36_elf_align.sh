#!/bin/bash
# t36: ELF tables at offsets not aligned for their entries are refused or
# skipped (no server; the test reads a copy of its own binary).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v '/cub_ctv\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t36" "$HERE/t36_elf_align.c" "${SRCS[@]}" -lm \
  || { echo "t36 FAIL: build"; exit 1; }
LANG=C "$T/t36" "$T/copy" || exit 1
