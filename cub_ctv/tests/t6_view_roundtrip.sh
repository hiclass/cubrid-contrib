#!/bin/bash
# t6: record -> replay round trip of the frame model (no server needed).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/../src
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
W=-Wl,--wrap=thr_index_of_tid_mem,--wrap=thr_waiters_mem,--wrap=thr_waiters_mem2,--wrap=tran_identity_cached
mapfile -t SRCS < <(sh "$HERE/../build.sh" --list-sources | grep -v '/cub_ctv\.c$')
gcc -O1 -Wall ${CTV_TEST_CFLAGS:-} -I"$SRC" -o "$T/t6" "$HERE/t6_view_roundtrip.c" \
  "${SRCS[@]}" $W || { echo "t6 FAIL: build"; exit 1; }
# the zone the record is made in: any UTC offset the system clock can carry
# (a POSIX TZ string goes to 24:59:59 either way) replays as recorded
for tz in UTC Asia/Seoul America/St_Johns XYZ-24:59:59 XYZ+24:59:59; do
  TZ=$tz "$T/t6" record "$T/r.rec" > "$T/a.out" || { echo "t6 FAIL: record (TZ=$tz)"; exit 1; }
  TZ=UTC "$T/t6" replay "$T/r.rec" > "$T/b.out" 2>&1 || { cat "$T/b.out"; echo "t6 FAIL: replay (TZ=$tz)"; exit 1; }
  cmp -s "$T/a.out" "$T/b.out" || { diff "$T/a.out" "$T/b.out" | head; echo "t6 FAIL: replay differs (TZ=$tz)"; exit 1; }
done
grep -q "^Q " "$T/r.rec" && grep -q "%25" "$T/r.rec" && grep -q " ~" "$T/r.rec" \
  || { echo "t6 FAIL: record lacks chains or escapes"; exit 1; }
grep -q -- "-> thr=" "$T/a.out" || { echo "t6 FAIL: wait chain not rendered"; exit 1; }
echo "t6 PASS: record -> replay identical ($(grep -c . "$T/r.rec") record lines), the frame time too, recorded in UTC, +0900, -0330, +24:59:59 and -24:59:59"
