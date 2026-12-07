#!/usr/bin/env python3
"""t37: Ctrl-Z where the stop cannot happen (no server).  A session leader's
process group is orphaned (ssh -t host cub_ctv -i, docker exec -it): the
kernel discards the stop.  The tool must take the terminal back at once -
alternate screen, raw keys - not go on drawing on the main screen with
echo on.  Then q ends it as usual.
Scene 2: the same where the stop happens (a shell-like parent in the
session puts the tool in a group of its own, in the foreground): Ctrl-Z
stops it with the terminal given back, fg brings the screen and raw keys
back, q quits."""
import os, pty, fcntl, termios, struct, time, select, signal, sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.environ.get("CUB_CTV_TOOL", os.path.join(HERE, "..", "cub_ctv"))
REC = os.path.join(HERE, "fixtures", "demodb-live.rec")

def fail(m):
    print("t37 FAIL:", m)
    sys.exit(1)

def read_for(fd, sec, buf=b""):
    t = time.time()
    while time.time() - t < sec:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                d = os.read(fd, 1 << 16)
            except OSError:
                break
            buf += d
    return buf

def start(job_control):
    pid, fd = pty.fork()        # the child is a session leader
    if pid == 0:
        os.environ.pop("COLUMNS", None)
        os.environ.update(LANG="en_US.UTF-8", TERM="xterm")
        argv = ["cub_ctv", "--replay", REC, "--replay-speed", "0.2"]
        if not job_control:
            os.execv(TOOL, argv)            # its group is orphaned
        # a shell: the tool in a group of its own, in the foreground
        signal.signal(signal.SIGTTOU, signal.SIG_IGN)
        c = os.fork()
        if c == 0:
            os.setpgid(0, 0)
            signal.signal(signal.SIGTTOU, signal.SIG_DFL)
            os.execv(TOOL, argv)
        os.setpgid(c, c)
        os.tcsetpgrp(0, c)
        while True:
            _, st = os.waitpid(c, os.WUNTRACED)
            if os.WIFSTOPPED(st):
                os.tcsetpgrp(0, os.getpgrp())
                os.write(1, b"<<STOPPED>>")
                time.sleep(0.5)
                os.tcsetpgrp(0, c)          # fg
                os.kill(-c, signal.SIGCONT)
                continue
            os._exit(os.WEXITSTATUS(st) if os.WIFEXITED(st) else 99)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    return pid, fd

def wait_screen(fd):
    buf, t = b"", time.time()
    while b"\x1b[?1049h" not in buf and time.time() - t < 10:
        buf = read_for(fd, 0.1, buf)
    if b"\x1b[?1049h" not in buf:
        fail("no screen")

def quit_ok(pid, fd, what):
    os.write(fd, b"q")
    t = time.time()
    while time.time() - t < 5:
        read_for(fd, 0.1)
        p, s = os.waitpid(pid, os.WNOHANG)
        if p:
            if not os.WIFEXITED(s) or os.WEXITSTATUS(s) != 0:
                fail("%s: q ended it with %#x" % (what, s))
            return
    fail("%s: q did not end it" % what)

def raw_and_screen(fd, out):
    lf = termios.tcgetattr(fd)[3]
    back = out.rfind(b"\x1b[?1049h") > out.rfind(b"\x1b[?1049l")
    return back and not lf & (termios.ICANON | termios.ECHO), back, lf

pids = []
try:
    # 1: the stop is discarded
    pid, fd = start(False)
    pids.append(pid)
    wait_screen(fd)
    os.write(fd, b"\x1a")      # Ctrl-Z
    after = read_for(fd, 1.0)
    if os.waitpid(pid, os.WNOHANG)[0]:
        fail("Ctrl-Z ended the tool")
    ok, back, lf = raw_and_screen(fd, after)
    if not ok:
        fail("after a discarded stop: alternate screen again %s, ICANON %d, ECHO %d"
             % (back, bool(lf & termios.ICANON), bool(lf & termios.ECHO)))
    quit_ok(pid, fd, "discarded stop")
    pids.remove(pid)
    # 2: the stop happens, then fg
    pid, fd = start(True)
    pids.append(pid)
    wait_screen(fd)
    os.write(fd, b"\x1a")
    out, t = b"", time.time()
    while b"<<STOPPED>>" not in out and time.time() - t < 5:
        out = read_for(fd, 0.05, out)
    if b"<<STOPPED>>" not in out:
        fail("Ctrl-Z did not stop the tool in a group with job control")
    stop_at = out.index(b"<<STOPPED>>")
    lf = termios.tcgetattr(fd)[3]
    if out.rfind(b"\x1b[?1049l", 0, stop_at) < 0 or not lf & termios.ICANON:
        fail("stopped without the terminal given back (main screen %s, ICANON %d)"
             % (out.rfind(b"\x1b[?1049l", 0, stop_at) >= 0, bool(lf & termios.ICANON)))
    after = read_for(fd, 1.5)
    ok, back, lf = raw_and_screen(fd, after)
    if not ok:
        fail("after fg: alternate screen again %s, ICANON %d, ECHO %d"
             % (back, bool(lf & termios.ICANON), bool(lf & termios.ECHO)))
    quit_ok(pid, fd, "after fg")
    pids.remove(pid)
finally:
    for p in pids:
        try:
            os.killpg(p, signal.SIGKILL)
        except OSError:
            pass
        try:
            os.kill(p, signal.SIGKILL)
            os.waitpid(p, 0)
        except OSError:
            pass
print("t37 PASS: Ctrl-Z in an orphaned process group (stop discarded): the screen and raw keys come back at once;"
      " with job control: stopped with the terminal given back, fg restores them; q quits after both")
