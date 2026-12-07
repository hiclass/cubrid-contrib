#!/usr/bin/env python3
"""t40: the terminal on the two other ways a full-screen run changes (no server).
  1 die() on the full screen (a record damaged in its third frame: the
    index passes, the frame read refuses): the alternate screen is left,
    the cursor shown, the modes put back, and the message comes on the
    main screen; exit 1
  2 a resize (SIGWINCH) from 120x40 to 60x20: the frames after it fit the
    new size (no line wraps past its rows)"""
import os, pty, fcntl, termios, struct, time, select, signal, sys, re, tempfile, unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.environ.get("CUB_CTV_TOOL", os.path.join(HERE, "..", "cub_ctv"))
REC = os.path.join(HERE, "fixtures", "demodb-live.rec")
ESC = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")

def fail(m):
    print("t40 FAIL:", m)
    sys.exit(1)

def cols(s):
    return sum(2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in s)

def start(rec, c, r):
    pid, fd = pty.fork()
    if pid == 0:
        os.environ.pop("COLUMNS", None)
        os.environ.update(LANG="en_US.UTF-8", TERM="xterm")
        os.execv(TOOL, ["cub_ctv", "--replay", rec, "--replay-speed", "4", "--en"])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", r, c, 0, 0))
    return pid, fd

def read_for(fd, sec, buf=b""):
    t = time.time()
    while time.time() - t < sec:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                d = os.read(fd, 1 << 16)
            except OSError:
                break
            if not d:
                break
            buf += d
    return buf

# 1: die on the full screen
f, n = [], 0
for line in open(REC):
    tok = line.split()
    n += tok[:1] == ["F"]
    if n == 3 and tok[:1] == ["C"] and "done" not in f:
        tok[12] = "nan"
        line = " ".join(tok) + "\n"
        f.append("done")
    f.append(line)
bad = tempfile.NamedTemporaryFile("w", suffix=".rec", delete=False)
bad.write("".join(l for l in f if l != "done"))
bad.close()
try:
    pid, fd = start(bad.name, 100, 30)
    buf, st, t = b"", None, time.time()
    while time.time() - t < 15:
        buf = read_for(fd, 0.1, buf)
        p, s = os.waitpid(pid, os.WNOHANG)
        if p:
            st = s
            break
    buf = read_for(fd, 0.3, buf)
    if st is None:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        fail("die: the tool did not end")
    on, off = buf.rfind(b"\x1b[?1049h"), buf.rfind(b"\x1b[?1049l")
    msg = buf.find(b"malformed record file")
    lf = termios.tcgetattr(fd)[3]
    if not os.WIFEXITED(st) or os.WEXITSTATUS(st) != 1:
        fail("die: status %r" % st)
    if on < 0 or off < on:
        fail("die: the alternate screen not left (entered %d, left %d)" % (on, off))
    if buf.rfind(b"\x1b[?25h") < on:
        fail("die: the cursor not shown again")
    if msg < off:
        fail("die: the message not on the main screen (message at %d, screen left at %d)" % (msg, off))
    if not lf & termios.ICANON or not lf & termios.ECHO:
        fail("die: terminal modes not put back (ICANON %d, ECHO %d)" % (bool(lf & termios.ICANON), bool(lf & termios.ECHO)))
finally:
    os.unlink(bad.name)

# 2: a resize while it runs
pid, fd = start(REC, 120, 40)
try:
    buf = b""
    t = time.time()
    while buf.count(b"\x1b[H\x1b[2J") < 2 and time.time() - t < 10:
        buf = read_for(fd, 0.1, buf)
    at = len(buf)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 20, 60, 0, 0))   # the kernel sends SIGWINCH
    buf = read_for(fd, 2.5, buf)
finally:
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
after = buf[at:].decode("utf-8", "replace").split("\x1b[H\x1b[2J")[1:-1]
if not after:
    fail("resize: no frame drawn after it")
for fr in after:
    lines = ESC.sub("", fr.split("\x1b[?1049l")[0]).replace("\r", "").rstrip("\n").split("\n")
    rows = sum(max(1, -(-cols(l) // 60)) for l in lines)
    if rows > 19:
        fail("resize to 60x20: a frame after it takes %d rows" % rows)
print("t40 PASS: die() on the full screen leaves it, shows the cursor, puts the modes back and prints on the main screen;"
      " %d frames after a resize to 60x20 fit it" % len(after))
