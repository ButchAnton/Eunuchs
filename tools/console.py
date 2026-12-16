#!/usr/bin/env python3
"""console.py: run QEMU with its serial console on a pseudo-terminal, so the
window's size reaches Eunuchs.

    tools/console.py qemu-system-riscv64 ARGS...

A serial line can't say how big the window at the other end is. Eunuchs asks
at boot (ESC [ 18 t) and takes the terminal's answer, ESC [ 8 ; rows ; cols t,
out of its input whenever one comes (see tty(4)). This wrapper sends that
answer each time the Mac's window changes size (SIGWINCH), so `stty size`,
the shell and curses programs follow a resize at once. Everything else is
passed through untouched, both ways; the terminal is put in raw mode while
QEMU runs (QEMU's own -nographic keys, such as -echr's, still work).

Without a terminal on standard input, QEMU is just run. If standard output
is not the terminal (make wrapped by grc or a pager), the console is written
to /dev/tty instead, so it is neither buffered nor lost: otherwise QEMU would
be left with the Mac's terminal in cooked mode, where keys arrive a line at a
time and the Mac itself takes ^O (discard output), ^C and the like.
"""
import errno
import fcntl
import os
import select
import signal
import struct
import sys
import termios
import tty


def size(fd):
    try:
        rows, cols, _, _ = struct.unpack("HHHH", fcntl.ioctl(fd, termios.TIOCGWINSZ, b"\0" * 8))
        return rows, cols
    except OSError:
        return 0, 0


def main():
    argv = sys.argv[1:]
    if not argv:
        sys.exit("usage: console.py QEMU [ARGS...]")
    if not os.isatty(0):
        os.execvp(argv[0], argv)
    out = 1
    if not os.isatty(1):
        try:
            out = os.open("/dev/tty", os.O_WRONLY | os.O_NOCTTY)
        except OSError:
            os.execvp(argv[0], argv)

    master, slave = os.openpty()
    tty.setraw(slave)                       # bytes pass as they are, both ways
    rows, cols = size(0)
    if rows and cols:
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    pid = os.fork()
    if pid == 0:
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
        for fd in (0, 1, 2):
            os.dup2(slave, fd)
        os.close(master)
        os.close(slave)
        try:
            os.execvp(argv[0], argv)
        except OSError as e:
            os.write(2, ("console.py: %s: %s\n" % (argv[0], e.strerror)).encode())
            os._exit(127)
    os.close(slave)

    resized = [False]

    def on_winch(sig, frame):
        resized[0] = True

    signal.signal(signal.SIGWINCH, on_winch)
    saved = termios.tcgetattr(0)
    tty.setraw(0)
    status = 0
    try:
        while True:
            if resized[0]:
                resized[0] = False
                r, c = size(0)
                if r and c:
                    os.write(master, b"\x1b[8;%d;%dt" % (r, c))
            try:
                ready, _, _ = select.select([0, master], [], [])
            except InterruptedError:
                continue
            if master in ready:
                try:
                    data = os.read(master, 65536)
                except OSError as e:
                    if e.errno == errno.EIO:        # QEMU has gone
                        break
                    raise
                if not data:
                    break
                os.write(out, data)
            if 0 in ready:
                data = os.read(0, 65536)
                if not data:
                    break
                os.write(master, data)
    finally:
        termios.tcsetattr(0, termios.TCSAFLUSH, saved)
        try:
            _, st = os.waitpid(pid, 0)
            status = os.waitstatus_to_exitcode(st)
        except ChildProcessError:
            pass
    sys.exit(status if status >= 0 else 128 - status)


if __name__ == "__main__":
    main()
