#!/bin/bash
# t33: frame times are the recording system's (no server).  Every F line
# may end in the UTC offset of the recording system at that frame; the
# replay shows the time of that clock whatever the viewer's zone is (no zone
# shown), and a frame without it in UTC.  A JSON document carries "time"
# (ISO 8601 with the offset, or Z) beside "ts".
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOOL=${CUB_CTV_TOOL:-$HERE/../cub_ctv}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "t33 FAIL: $*"; exit 1; }
REC=$HERE/fixtures/demodb-live.rec
view() { # tz, record, options...: the replay output, the viewer's zone set to tz
  local tz=$1 rec=$2; shift 2
  env -u COLUMNS LANG=C TZ=$tz "$TOOL" --replay "$rec" --replay-speed 0 --en "$@" 2>&1
}
same_everywhere() { # name, record, options...
  local name=$1 rec=$2; shift 2
  view UTC "$rec" "$@" > "$T/a"; view Asia/Seoul "$rec" "$@" > "$T/b"; view America/New_York "$rec" "$@" > "$T/c"
  cmp -s "$T/a" "$T/b" && cmp -s "$T/a" "$T/c" || fail "$name: the output depends on the viewer's zone"
}
# 1: frames without the offset (records made before it was written): shown
#    in UTC, the same in every zone; the JSON time ends in Z
same_everywhere "no offset" "$REC"
same_everywhere "no offset, JSON" "$REC" --json
view Asia/Seoul "$REC" | grep -q '^--- 13:13:33  ' || fail "no offset: not shown in UTC"
view Asia/Seoul "$REC" --json | head -1 | grep -q '"ts":1793193213,"time":"2026-10-28T13:13:33Z"' || fail "no offset: JSON time"
# 2: an offset on every frame, +0900 then +1000 from the fifth frame (a
#    summer time switch): each frame shows its own
awk '$1 == "F" { f++; $0 = $0 " " (f < 5 ? 32400 : 36000) } { print }' "$REC" > "$T/tz.rec"
same_everywhere "offsets" "$T/tz.rec"
same_everywhere "offsets, JSON" "$T/tz.rec" --json
view UTC "$T/tz.rec" | grep '^--- ' | awk '{ print $2 }' > "$T/t"
[ "$(sed -n 1p "$T/t")" = "22:13:33" ] || fail "offset +0900: $(sed -n 1p "$T/t")"
[ "$(sed -n 5p "$T/t")" = "23:13:35" ] || fail "offset +1000 from frame 5: $(sed -n 5p "$T/t")"
view UTC "$T/tz.rec" --json | head -1 | grep -q '"time":"2026-10-28T22:13:33+09:00"' || fail "JSON time with +09:00"
awk '$1 == "F" { f++; $0 = $0 " -16200" } { print }' "$REC" > "$T/neg.rec"
view UTC "$T/neg.rec" | grep -m1 '^--- ' | grep -q '^--- 08:43:33  ' || fail "a negative offset with minutes"
view UTC "$T/neg.rec" --json | head -1 | grep -q '"time":"2026-10-28T08:43:33-04:30"' || fail "JSON time with -04:30"
# 3: the summary screen (pty) too: no other time than the recorded one
python3 - "$TOOL" "$T/tz.rec" <<'PY' || fail "summary screen time"
import os, pty, fcntl, termios, struct, time, select, re, sys
for tz in ("UTC", "Asia/Seoul"):
    pid, fd = pty.fork()
    if pid == 0:
        os.environ.update(LANG="en_US.UTF-8", TERM="xterm", TZ=tz)
        os.execv(sys.argv[1], ["cub_ctv", "--replay", sys.argv[2], "--replay-speed", "4", "--en"])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
    buf, t = b"", time.time()
    while time.time() - t < 2:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                buf += os.read(fd, 1 << 16)
            except OSError:
                break
    os.kill(pid, 15)
    os.waitpid(pid, 0)
    if b"22:13:33" not in buf:
        sys.exit("TZ=%s: no 22:13:33 on the summary screen" % tz)
PY
# 4: an offset out of range or not an integer is a damaged record
bad() { # name, value
  awk -v v="$2" '$1 == "F" && !d { $0 = $0 " " v; d = 1 } { print }' "$REC" > "$T/bad.rec"
  n=$(grep -n '^F ' "$T/bad.rec" | head -1 | cut -d: -f1)
  out=$(view UTC "$T/bad.rec" --json); rc=$?
  [ $rc -ne 0 ] && echo "$out" | grep -q "malformed record file at .*bad.rec:$n" || fail "$1 accepted (exit $rc)"
}
bad "offset 50401 (over 14 h)" 50401
bad "offset -50401" -50401
bad "offset 3.5" 3.5
bad "offset +x" x
bad "offset empty sign" -
echo "t33 PASS: frame times are the recording system's clock (+0900, +1000 from frame 5, -0430) the same in every viewer zone, without an offset UTC; JSON time ISO 8601 with the offset or Z; bad offsets refused"
