#!/bin/bash
# t42: past OS_MAX (thread, CS) pairs in a window the state is not known,
# never another pair's (no server; target reads replaced).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v -e '/cub_ctv\.c$' -e '/ctv_sampler\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$HERE/../src" -o "$T/t42" "$HERE/t42_os_table_full.c" "${SRCS[@]}" -lm \
  -Wl,--wrap=mono_s,--wrap=thr_index_of_tid_mem,--wrap=thr_slot_is,--wrap=thr_tid_of,--wrap=os_task_comm,--wrap=os_task_state,--wrap=cs_owner_now \
  || { echo "t42 FAIL: build"; exit 1; }
LANG=C timeout 60 "$T/t42" || exit 1
