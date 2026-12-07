#!/bin/bash
# t38: a wait chain is kept only when the CS queue heads read again after
# the walk are the ones walked from (no server; walk and reads replaced).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_sampler\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t38" "$HERE/t38_chain_moved.c" "${SRCS[@]}" -lm \
  -Wl,--wrap=mono_s,--wrap=thr_waiters_mem2,--wrap=cs_queues_now || { echo "t38 FAIL: build"; exit 1; }
LANG=C timeout 60 "$T/t38" || exit 1
