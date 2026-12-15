#!/usr/bin/env python3
"""Run the full Eunuchs test scenario (make test).

Stages run against a scratch copy of the disk image, so build/fs.img is
untouched. Each stage's console output goes to build/test-logs/<stage>.log;
on failure the tail of the log is shown.
"""
import argparse
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


# Terminal control sequences from the shell's line editor (colors, cursor
# movement, OSC 133 prompt marks): dropped from what tests match against.
ESCAPES = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[78=>]")


class Console:
    """Minimal expect: drive the guest's serial console."""

    def __init__(self, cmd, log):
        import select  # noqa: F401
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.buf = b""
        self.raw = b""          # undecoded tail: possibly the start of an escape sequence
        self.log = log

    def _add(self, d):
        self.raw += d
        cut = self.raw.rfind(b"\x1b")
        keep = b""
        if cut >= 0 and not ESCAPES.match(self.raw, cut) and len(self.raw) - cut < 64:
            self.raw, keep = self.raw[:cut], self.raw[cut:]
        text = ESCAPES.sub(b"", self.raw)
        self.raw = keep
        self.buf += text
        self.log.write(text.decode("utf-8", "replace"))

    def expect(self, text, timeout=10):
        import select
        end = time.time() + timeout
        want = text.encode()
        while want not in self.buf:
            left = end - time.time()
            if left <= 0:
                raise TimeoutError("expected %r" % text)
            r, _, _ = select.select([self.p.stdout], [], [], min(left, 0.2))
            if r:
                d = os.read(self.p.stdout.fileno(), 65536)
                if not d:
                    raise EOFError("console closed while expecting %r" % text)
                self._add(d)
        i = self.buf.index(want) + len(want)
        self.buf = self.buf[i:]

    def send(self, data):
        self.p.stdin.write(data.encode() if isinstance(data, str) else data)
        self.p.stdin.flush()

    def line(self, text):
        self.send(text + "\r")

    def log_text(self):
        self.log.flush()
        return open(self.log.name).read()

    def close(self):
        self.p.kill()
        self.p.wait()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", required=True, help="QEMU command without the disk")
    ap.add_argument("--image", required=True)
    ap.add_argument("--mkfs", required=True)
    ap.add_argument("--timeout", type=float, default=60)
    ap.add_argument("--append", default="", help="extra kernel options for every boot")
    ap.add_argument("--programs", default=os.path.join(ROOT, "build", "user", "stripped"),
                    help="the programs in the image (to compare files copied out of it)")
    a = ap.parse_args()

    build = os.path.join(ROOT, "build")
    logs = os.path.join(build, "test-logs")
    os.makedirs(logs, exist_ok=True)
    img = os.path.join(build, "test-fs.img")
    shutil.copyfile(a.image, img)
    disk = ["-global", "virtio-mmio.force-legacy=false",
            "-drive", "file=%s,if=none,format=raw,id=hd0" % img,
            "-device", "virtio-blk-device,drive=hd0"]
    results = []

    def stage(name, cmd, expect_rc=0, expect=(), forbid=()):
        t0 = time.time()
        log = os.path.join(logs, name + ".log")
        try:
            p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=a.timeout)
            out, rc = p.stdout.decode("utf-8", "replace"), p.returncode
        except subprocess.TimeoutExpired as e:
            out = (e.stdout or b"").decode("utf-8", "replace") + "\n*** TIMEOUT\n"
            rc = "timeout"
            subprocess.run(["pkill", "-f", img], stderr=subprocess.DEVNULL)
        with open(log, "w") as f:
            f.write(out)
        problems = []
        if rc != expect_rc:
            problems.append("exit status %s, expected %s" % (rc, expect_rc))
        problems += ["missing: %r" % m for m in expect if m not in out]
        problems += ["unexpected: %r" % m for m in forbid if m in out]
        ok = not problems
        results.append((name, ok, time.time() - t0))
        print("  %-22s %s  (%.1fs)" % (name, "ok" if ok else "FAILED: " + "; ".join(problems),
                                       time.time() - t0), flush=True)
        if not ok:
            print("    --- last lines of %s ---" % os.path.relpath(log, ROOT))
            for line in out.splitlines()[-30:]:
                print("    " + line)
        return ok

    qemu = shlex.split(a.qemu) + disk

    def boot(name, opts, **kw):
        return stage(name, qemu + ["-append", "panic=shutdown lockdep=panic %s %s" % (opts, a.append)], **kw)

    def fsck(name, **kw):
        return stage(name, [a.mkfs, "--check", img], **kw)

    def interactive(name, steps, extra=(), image=None):
        """steps: (send, expect[, prompt[, timeout]]) tuples. send is a command
        line (then we wait for `expect` and the next prompt, unless
        prompt=False) or bytes for raw keys like ^C (sent after a short pause
        so the target is running). image: a disk of its own instead of the
        shared one."""
        t0 = time.time()
        logpath = os.path.join(logs, name + ".log")
        cmd = qemu
        if image:
            cmd = [arg.replace("file=%s," % img, "file=%s," % image) for arg in qemu]
        with open(logpath, "w") as log:
            con = Console(cmd + list(extra) + ["-append", "panic=shutdown lockdep=panic " + a.append], log)
            problem = None
            try:
                con.expect("root@eunuchs:/# ", 20)
                for step in steps:
                    send, want = step[0], step[1]
                    prompt = step[2] if len(step) > 2 else True
                    tmo = step[3] if len(step) > 3 else 10
                    if isinstance(send, bytes):
                        time.sleep(0.5)
                        con.send(send)
                    elif send is not None:
                        con.line(send)
                    if want:
                        con.expect(want, tmo)
                    if prompt:
                        con.expect("@eunuchs:", tmo)    # the next prompt: command finished
                        con.expect(" ")
            except Exception as e:
                problem = "%s (after sending %r)" % (e, send)
            con.close()
        ok = problem is None
        results.append((name, ok, time.time() - t0))
        print("  %-22s %s  (%.1fs)" % (name, "ok" if ok else "FAILED: " + problem, time.time() - t0),
              flush=True)
        if not ok:
            print("    --- last lines of %s ---" % os.path.relpath(logpath, ROOT))
            for line in open(logpath).read().splitlines()[-25:]:
                print("    " + line)

    def free_port():
        import socket
        so = socket.socket()
        so.bind(("127.0.0.1", 0))
        port = so.getsockname()[1]
        so.close()
        return port

    def network(name, opts, script):
        """Boot with a NIC (QEMU user networking) whose guest ports 80, 5000
        and UDP 7 are forwarded to free host ports; then run script(con, ports)
        against the console and the network. Captures build/test-logs/<name>.pcap."""
        t0 = time.time()
        logpath = os.path.join(logs, name + ".log")
        ports = {"http": free_port(), "data": free_port(), "udp": free_port()}
        net = ["-netdev", "user,id=net0,hostfwd=tcp:127.0.0.1:%d-:80,hostfwd=tcp:127.0.0.1:%d-:5000,"
               "hostfwd=udp:127.0.0.1:%d-:7" % (ports["http"], ports["data"], ports["udp"]),
               "-device", "virtio-net-device,netdev=net0",
               "-object", "filter-dump,id=pcap0,netdev=net0,file=%s" %
               os.path.join(logs, "".join(c if c.isalnum() else "-" for c in name) + ".pcap")]
        with open(logpath, "w") as log:
            con = Console(qemu + net + ["-append", "panic=shutdown lockdep=panic %s %s" %
                                        (opts, a.append)], log)
            problem = None
            try:
                con.expect("root@eunuchs:/# ", 20)
                script(con, ports)
            except Exception as e:
                problem = "%s: %s" % (type(e).__name__, e)
            con.close()
        ok = problem is None
        results.append((name, ok, time.time() - t0))
        print("  %-22s %s  (%.1fs)" % (name, "ok" if ok else "FAILED: " + problem, time.time() - t0),
              flush=True)
        if not ok:
            print("    --- last lines of %s ---" % os.path.relpath(logpath, ROOT))
            for line in open(logpath).read().splitlines()[-25:]:
                print("    " + line)

    def cmd(con, line, want=None, timeout=10):
        if line.endswith("&"):                  # its output comes after the next prompt
            con.line(line)
            con.expect(want, timeout)
            return
        con.line(line)
        if want:
            con.expect(want, timeout)
        con.expect("@eunuchs:", timeout)
        con.expect(" ")

    def bulk_to_guest(con, ports, size):
        """Send `size` random bytes from the Mac to `nc -l 5000 | crc32` in the guest."""
        import socket
        import zlib
        blob = os.urandom(size)
        con.line("nc -l 5000 | crc32")
        con.expect("crc32")
        for _ in range(50):                     # until the listener is up
            try:
                so = socket.create_connection(("127.0.0.1", ports["data"]), timeout=60)
                so.sendall(blob)
                so.shutdown(socket.SHUT_WR)
                so.recv(1)
                so.close()
                break
            except (ConnectionResetError, BrokenPipeError, ConnectionRefusedError):
                time.sleep(0.2)
        t0 = time.time()
        con.expect("%08x %d" % (zlib.crc32(blob), size), 60)
        con.log.write("\n[harness: %d bytes in %.1f s]\n" % (size, time.time() - t0))
        con.expect("@eunuchs:", 10)

    def net_basics(con, ports):
        import socket
        import urllib.request
        cmd(con, "ping -c 2 gateway", "0% packet loss")
        cmd(con, "ping -c 2 localhost", "0% packet loss")
        cmd(con, "httpd &", "serving /www")
        cmd(con, "echod &", "echoing")
        page = urllib.request.urlopen("http://127.0.0.1:%d/" % ports["http"], timeout=10).read()
        assert b"Hello from Eunuchs" in page, "unexpected page %r" % page[:80]
        tcp = urllib.request.urlopen("http://127.0.0.1:%d/proc/net/tcp" % ports["http"],
                                     timeout=10).read()
        assert b"ESTABLISHED" in tcp, "own connection missing from /proc/net/tcp"
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.settimeout(5)
        u.sendto(b"udp echo test", ("127.0.0.1", ports["udp"]))
        assert u.recvfrom(100)[0] == b"udp echo test", "no UDP echo"
        bulk_to_guest(con, ports, 1 << 20)
        # guest -> Mac: the guest connects out to 10.0.2.2 (our 127.0.0.1)
        import zlib
        srv = socket.socket()
        srv.bind(("127.0.0.1", 0))
        srv.listen(1)
        srv.settimeout(30)
        con.line("crc32 /bin/sh; nc host %d < /bin/sh" % srv.getsockname()[1])
        c, _ = srv.accept()
        data = b""
        c.settimeout(30)
        while True:
            d = c.recv(65536)
            if not d:
                break
            data += d
        c.close()                               # nc waits for our FIN too
        con.expect("%08x %d /bin/sh" % (zlib.crc32(data), len(data)), 10)
        con.expect("@eunuchs:", 10)
        cmd(con, "netstat -s", "retransmits")

    def net_lossy(con, ports):
        """With net.drop=N every received packet (on lo too) is dropped with
        probability N%: our TCP at both ends must still deliver every byte."""
        import re
        cmd(con, "cat /bin/sh /bin/eutils /bin/utests /bin/nc /bin/ls > /tmp/big; crc32 /tmp/big",
            "/tmp/big")
        want = re.findall(r"([0-9a-f]{8} \d+) /tmp/big", con.log_text())[-1]
        cmd(con, "nc -l 6000 | crc32 > /tmp/got &", "[1]")
        cmd(con, "nc localhost 6000 < /tmp/big; sleep 1; cat /tmp/got", want, 60)
        bulk_to_guest(con, ports, 128 << 10)    # QEMU's TCP is the sender here: keep it short
        cmd(con, "netstat -s", "dropped on purpose")

    print("Eunuchs test scenario (logs in build/test-logs):")
    boot("kernel+user tests", "ktest utest tracedump=build/ktest-trace.bin",
         expect=["KTEST RESULT: PASS", "UTEST RESULT: PASS"], forbid=["filesystem error"])
    fsck("fsck after tests", expect=["clean"], forbid=["note: log holds"])
    boot("persistence", "utest=persist-check", expect=["UTEST RESULT: PASS"])
    # Power failure just after the commit point: recovery must replay it.
    boot("crash after commit", "utest=crash-commit-write", expect_rc=3,
         expect=["simulating a power failure"])
    fsck("fsck (committed log)", expect=["clean", "note: log holds a committed transaction"])
    boot("recovery replays", "utest=crash-commit-check",
         expect=["recovering: replaying committed transaction", "UTEST RESULT: PASS"])
    fsck("fsck after replay", expect=["clean"], forbid=["note: log holds"])
    # Power failure before the commit point: the transaction must vanish.
    boot("crash before commit", "utest=crash-log-write", expect_rc=3,
         expect=["simulating a power failure"])
    fsck("fsck (uncommitted)", expect=["clean"], forbid=["note: log holds"])
    boot("recovery discards", "utest=crash-log-check", expect=["UTEST RESULT: PASS"],
         forbid=["recovering: replaying"])
    fsck("fsck final", expect=["clean"])
    # Many processes on every CPU at once, with lockdep=panic and the lockup
    # watchdog armed (make stress runs the same for longer).
    boot("smp stress", "utest=stress", expect=["STRESS RESULT: PASS", "UTEST RESULT: PASS"],
         forbid=["LOCKDEP", "HUNG THREAD", "filesystem error"])
    fsck("fsck after stress", expect=["clean"], forbid=["note: log holds"])

    # Swapping: on a 64 MiB machine, a program uses 80 MiB, forks, and checks
    # every word in both processes (user/bin/memhog.c); the pages that don't
    # fit go to the swap partition and come back.
    interactive("swap", [
        ("memhog 80", "memhog: ok", True, 180),
        ("cat /proc/swaps", "disk0p5"),
        ("grep oom /proc/vmstat", "oom 0"),
        # swapoff: refused while the pages in swap can't fit; then, with
        # them gone, swap off and on again
        ("memhog -q -h 10 70 &", "checking in 10 s", False, 60),
        ("swapoff", "Out of memory"),
        (None, "memhog: ok", False, 180),
        ("swapoff; echo rc=$?", "rc=0"),
        ("swapon", "no swap space in use"),
        ("swapon -a", "disk0p5"),
    ], extra=["-m", "64M"])

    # The memory tools (curses top too: q quits it)
    interactive("vm tools", [
        ("top -b -n 1", "COMMAND"),
        ("top", "COMMAND", False),
        (b"q", None),
        ("free -h", "Swap:"),
        ("vmstat 1 2", "swpd"),
        ("vmstat -s", "asid_bits"),
        ("ps v", "MAJFLT"),
        ("pmap 1", "total KiB"),
        ("cat /bin/tcc > /dev/null; fincore /bin/tcc", "/bin/tcc"),
        ("dropcache", "dropped"),
        ("fincore -v /bin/tcc", "[....."),
        ("swapon", "disk0p5"),
    ])

    # The shell, driven like a user at the console.
    interactive("interactive shell", [
        ("echo hello | cat", "hello"),
        ("ls / | grep bin > /tmp/x; cat /tmp/x", "bin\r\n"),
        ("echo abc > /tmp/f; wc -c /tmp/f", "4"),
        ("cat", None, False), (b"\x03", None),             # ^C interrupts cat
        ("echo status=$?", "status=130"),
        ("sleep 30", None, False), (b"\x1a", "esh: suspended  sleep 30"),  # ^Z
        ("jobs", "[1]  + suspended  sleep 30"),
        ("kill %1", "[1]  + terminated  sleep 30"),    # reported as soon as it happens
        ("sleep 1 &", "[1] "), ("wait", None),
        ("V=hi sh -c 'echo inner=$V'", "inner=hi"),
        ("mkdir -p /tmp/p/q/r && mkdir -p /tmp/p/q && touch /tmp/p/q/r/f && ls /tmp/p/q/r", "f"),
        ("rm -rf /tmp/p && rm -f /tmp/nonexistent && ls /tmp/p", "cannot access '/tmp/p'"),
        # sync finishes while another process keeps writing (new operations
        # wait for its commit instead of postponing it)
        ("i=0; while [ $i -lt 3000 ]; do echo x >> /tmp/w; i=$((i+1)); done & sync; sync; echo synced",
         "synced"),
        # an assignment keeps $? (s=$? saves the status), x=$(false) sets it
        ("false; s=$?; x=$(false); echo st=$s,$?", "st=1,1"),
        # cp -r copies a tree; a copied program keeps its execute bit
        ("mkdir -p /tmp/c/d && echo copied > /tmp/c/d/f && cp -r /tmp/c /tmp/c2 && cat /tmp/c2/d/f",
         "copied"),
        ("cp /bin/true /tmp/t && /tmp/t && echo still runs", "still runs"),
        # not onto itself (that would truncate it), and not into its own copy forever
        ("cp /tmp/c2/d/f /tmp/c2/d/f; cat /tmp/c2/d/f", "same file\r\ncopied"),
        ("cp -r /tmp/c /tmp/c/sub && ls /tmp/c/sub/d", "f"),
        ("false || echo or-ok && echo and-ok", "and-ok"),
        ("nosuch", "esh: command not found: nosuch"),
        ("segv null", "esh: segmentation fault (core dumped)  segv null"),
        ("x=(a b c); echo ${#x} $x[2] ${(U)x[3]}", "3 b C"),
        ("f() { echo f:$1; return 3 }; f arg; echo rc=$?", "rc=3"),
        ("for i in {1..3}; do print -n $i; done; echo", "123\r\n"),
        ("echo $(( 6 * 7 )) ${HOME:-none} ~", "42 / /"),
        ("[[ abc == a* ]] && echo cond-ok", "cond-ok"),
        ("cat <<EOF", None, False), ("one $((1+1))", None, False), ("EOF", "one 2"),
        ("ps -ef", "/bin/esh -l"),                         # cmdline from /proc/<pid>/cmdline
        ("ps -o pid=,comm= -p 1", "    1 init"),
        ("ps -o ppid= -p $$", "    1\r\n"),                # the console shell is init's child
        ("ls -l /etc/passwd", "-rw-r--r-- 1 root root 72 "),
        ("ls -d /tmp /bin", "/bin  /tmp"),
        ("more /etc/passwd", "guest:x:1000"),             # fits on a screen: shown, then exits
        ("for i in {1..60}; do echo pg $i; done | more", "--More--", False),
        (b"q", None),                                       # quits from the prompt
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("id", "uid=1000(guest)"),
        ("touch /etc/nope", "Permission denied"),
        ("exit", None),
        ("cat /proc/self/status | grep pgid", "pgid"),
    ])

    # The native toolchain and the editors: tcc compiles and runs a program (to
    # a file and with -run), make rebuilds a program from /usr/src, and both
    # editor personalities edit and save a file.
    # textutils (sort uniq cut tr nl tac rev paste comm cmp fold expand od
    # xxd strings cksum md5sum sha256sum). Expected text never appears in
    # the command line itself, which the console echoes.
    interactive("text tools", [
        ("printf 'b 2\\na 10\\nc 1\\n' | sort -n -k2 | tr '\\n' ,", "c 1,b 2,a 10,"),
        ("printf 'x\\ny\\nx\\n' | sort | uniq -c | tr -s ' ' | tr '\\n' ,", "2 x, 1 y,"),
        ("printf 'b\\na\\n' | sort -r -o /tmp/sorted && cat /tmp/sorted | paste -s -d=", "b=a"),
        ("echo a:b:c:d | cut -d: -f2,4", "b:d"),
        ("echo hello | tr a-z A-Z", "HELLO"),
        ("echo aaabbbccc | tr -s abc | rev", "cba"),
        ("echo 'x1y22z' | tr -cd '[:digit:]'; echo", "122"),
        ("printf 'x\\n\\ny\\n' | nl -s: | tail -1", "2:y"),
        ("seq 3 | tac | paste -s -d-", "3-2-1"),
        ("printf 'a\\nb\\n' > /tmp/cm1; printf 'b\\nc\\n' > /tmp/cm2; comm -3 /tmp/cm1 /tmp/cm2 | tr '\\t\\n' '_,'",
         "a,_c,"),
        ("echo hello > /tmp/h1; echo hellp > /tmp/h2; cmp /tmp/h1 /tmp/h2", "differ: byte 5, line 1"),
        ("echo abcdefghij | fold -w 4 | paste -s -d+", "abcd+efgh+ij"),
        ("printf 'a\\tb|\\n' | expand -t 4", "a   b|"),
        ("printf 'AB' | od -A x -t x1", "000000 41 42"),
        ("printf 'hi\\n' | xxd", "00000000: 6869 0a"),
        ("echo round-trip | xxd | xxd -r | tr a-z A-Z", "ROUND-TRIP"),
        ("printf 'xy\\001longword\\002' | strings | tr a-z A-Z", "LONGWORD"),
        ("cksum /tmp/h1", "3015617425 6 /tmp/h1"),
        ("md5sum /tmp/h1", "b1946ac92492d2347c6235b4d2611184"),
        ("cd /tmp && sha256sum h1 > sums && sha256sum -c sums; cd /", "h1: OK"),
        ("sha256sum /tmp/h1", "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03"),
    ])

    # sed, find and xargs
    interactive("sed, find, xargs", [
        ("seq 10 | sed -n '3,5p' | paste -s -d,", "3,4,5"),
        ("echo hello world | sed 's/o/0/g'", "hell0 w0rld"),
        ("seq 3 | sed '1!G;h;$!d' | paste -s -d,", "3,2,1"),
        ("echo abc | sed -E 's/(b)/[\\1]/'", "a[b]c"),
        ("echo ab | sed 's/\\(a\\)\\(b\\)/\\U\\2\\1/'", "BA"),
        ("seq 3 | sed ':a;N;$!ba;s/\\n/+/g'", "1+2+3"),
        ("seq 6 | sed -n '2~2p;$=' | paste -s -d,", "2,4,6,6"),
        ("seq 2 | sed '1a after' | paste -s -d,", "1,after,2"),
        ("echo foo > /tmp/i; sed -i.bak 's/foo/bar/' /tmp/i; cat /tmp/i /tmp/i.bak | paste -s -d,", "bar,foo"),
        ("mkdir -p /tmp/ft/a/b; touch /tmp/ft/x.txt /tmp/ft/a/y.txt; echo z > /tmp/ft/a/b/z.c", None),
        ("find /tmp/ft -name '*.txt' | sort | paste -s -d,", "/tmp/ft/a/y.txt,/tmp/ft/x.txt"),
        ("find /tmp/ft -type d | sort | paste -s -d,", "/tmp/ft,/tmp/ft/a,/tmp/ft/a/b"),
        ("find /tmp/ft -type f -size +0c", "/tmp/ft/a/b/z.c"),
        ("find /tmp/ft -empty | sort | xargs -n1 basename | paste -s -d+", "y.txt+x.txt"),
        ("find /tmp/ft -name '*.c' -exec cat {} + | tr z Z", "Z"),
        ("find /tmp/ft -name a -prune -o -type f -print", "/tmp/ft/x.txt"),
        ("printf 'a b\\nc\\n' | xargs -n 2 echo X | paste -s -d,", "X a b,X c"),
        ("printf '1\\n2\\n' | xargs -I@ echo '[@]' | paste -s -d,", "[1],[2]"),
        ("printf '1\\n' | xargs nonexistent-cmd; echo rc=$?", "rc=127"),
    ])

    # fileutils and sysutils
    interactive("file and system tools", [
        ("echo $(basename /x/y/file.txt .txt)-$(dirname /x/y/file.txt)", "file-/x/y"),
        ("cd /etc && realpath ../tmp/./ft/a/..; cd /", "/tmp/ft"),
        ("t=$(mktemp -d) && [ -d $t ] && echo $t | cut -c1-9", "/tmp/tmp."),
        ("chgrp guest /tmp/ft/x.txt && find /tmp/ft/x.txt -printf '%u:%g'; echo", "root:guest"),
        ("file /bin/ls", "ELF 64-bit LSB executable, UCB RISC-V, statically linked"),
        ("file /etc/passwd /tmp", "/tmp: directory"),
        ("echo abcdefgh | dd bs=1 skip=2 count=3 status=none; echo", "cde"),
        ("du -sh /bin | grep -c M", "1"),
        ("seq -w 8 10 | paste -s -d,", "08,09,10"),
        ("expr 2 + 3 '*' 4", "14"),
        ("expr hello : 'h\\(.*\\)o'", "ell"),
        ("/bin/test 5 -lt 3; echo t=$?", "t=1"),
        ("/bin/[ -d /etc -a ! -f /etc ]; echo u=$?", "u=0"),
        ("/bin/printf '%05.1f|%-3s|%x\\n' 3.14159 ab 255", "003.1|ab |ff"),
        ("echo me=$(whoami) h=$(hostname)", "me=root h=eunuchs"),
        ("groups guest", "guest : guest"),
        ("tty", "/dev/console"),
        ("FOO=bar printenv FOO | tr a-z A-Z", "BAR"),
        ("uptime", "load average"),
        ("cal 2 2024 | grep 29", "25 26 27 28 29"),
        ("sleep 1000 &", None),
        ("echo n=$(pgrep -c sleep)", "n=1"),
        ("test \"$(pidof sleep)\" = \"$!\"; echo p=$?", "p=0"),
        ("pkill sleep; sleep 0.2; pgrep sleep; echo rc=$?", "rc=1"),
        ("sleep 1000 &", None),
        ("killall -v sleep", "Killed sleep("),
        ("killall nothing-here", "no process found"),
        ("timeout 0.3 sleep 5; echo rc=$?", "rc=124"),
        ("timeout 5 true; echo rc=$?", "rc=0"),
        ("cd /tmp && nohup echo detached; cat /tmp/nohup.out; cd /", "ignoring input and appending output"),
        ("/bin/time sleep 0.2", "0m0.2"),
        ("watch -n 0.1 -c 1 true", "Every 0.1s: true"),
    ])

    # gzip, tar, diff, bc and awk
    interactive("gzip, tar, diff, bc, awk", [
        ("cp /usr/src/eunuchs/user/bin/sed.c /tmp/z.c && gzip /tmp/z.c && ls /tmp/z.c*", "/tmp/z.c.gz"),
        ("gzip -l /tmp/z.c.gz | awk 'NR == 2 { print ($1 < $2 / 2) ? \"well compressed\" : \"poorly\" }'",
         "well compressed"),
        ("zcat /tmp/z.c.gz | cmp - /usr/src/eunuchs/user/bin/sed.c && echo zcat same", "zcat same"),
        ("gunzip /tmp/z.c.gz && cmp /tmp/z.c /usr/src/eunuchs/user/bin/sed.c && ls /tmp/z.c*", "/tmp/z.c\r\n"),
        ("echo garbage | gzip -d; echo rc=$?", "not in gzip format"),
        ("cd /tmp && tar czf t.tgz /usr/src/eunuchs/user/bin 2>/dev/null; "
         "[ $(tar tf t.tgz | wc -l) -eq $(find /usr/src/eunuchs/user/bin | wc -l) ] && echo counts agree; cd /",
         "counts agree"),
        ("mkdir -p /tmp/tx && tar xzf /tmp/t.tgz -C /tmp/tx && diff -r /usr/src/eunuchs/user/bin "
         "/tmp/tx/usr/src/eunuchs/user/bin && echo trees match", "trees match"),
        ("tar tvf /tmp/t.tgz usr/src/eunuchs/user/bin/tar.c", "root/root"),
        ("printf 'a\\nb\\nc\\n' > /tmp/d1; printf 'a\\nB\\nc\\nd\\n' > /tmp/d2; diff /tmp/d1 /tmp/d2 | paste -s -d' '",
         "2c2 < b --- > B 3a4 > d"),
        ("diff -u /tmp/d1 /tmp/d2 | grep @@", "@@ -1,3 +1,4 @@"),
        ("diff /tmp/d1 /tmp/d1; echo same=$?", "same=0"),
        ("echo '2^100' | bc", "1267650600228229401496703205376"),
        ("echo 'scale=20; 4*a(1)' | bc -l", "3.14159265358979323844"),
        ("echo 'define f(n) { if (n < 2) return (n); return (f(n-1) + f(n-2)) }; f(20)' | bc", "6765"),
        ("echo 'obase=16; 255' | bc", "FF"),
        ("awk -F: '{print $1 \"=\" $3}' /etc/passwd | paste -s -d,", "root=0,guest=1000"),
        ("seq 10 | awk '{ s += $1 } END { print \"sum\", s, NR }'", "sum 55 10"),
        ("echo 'b 2 a 1' | awk '{ for (i = 1; i < NF; i += 2) v[$i] = $(i+1); n = 0; "
         "for (k in v) n += v[k]; printf \"%s:%d\\n\", toupper($1), n }'", "B:3"),
        ("echo hello world | awk '{ gsub(/o/, \"0\"); print length($0), $2 }'", "11 w0rld"),
        ("awk 'BEGIN { while ((\"seq 3\" | getline x) > 0) s = s x; print \"got\" s }'", "got123"),
    ])

    # CPU accounting (rusage, times), load average, truncate, statfs/df,
    # mount/umount and symbolic links
    interactive("time, mounts, links", [
        ("/bin/time -p awk 'BEGIN { for (i = 0; i < 200000; i++) s += i }' 2>&1 | "
         "awk '/^user/ { u = $2 } /^sys/ { s = $2 } END { print (u > s) ? toupper(\"yes\") : \"no\" }'", "YES"),
        ("time sleep 0.1", "system"),
        ("awk '{ print ($4 ~ /^[0-9]+\\/[0-9]+$/) ? \"fmt\" \"-ok\" : \"bad\" }' /proc/loadavg", "fmt-ok"),
        ("uptime", "load average: "),
        ("grep -c _ms /proc/self/status", "4"),
        ("printf abcdef > /tmp/tr; truncate -s 3 /tmp/tr; truncate -s 5 /tmp/tr; od -c /tmp/tr | head -1",
         "a   b   c  \\0  \\0"),
        ("seq 100 > /tmp/dd1; dd if=/dev/zero of=/tmp/dd1 bs=4 seek=1 count=1 status=none; wc -c < /tmp/dd1",
         "8"),
        ("df / | tail -1 | awk '{ print $1 \":\" $NF }'", "disk0p3:/"),
        ("df -T /proc | tail -1", "proc"),
        ("grep home /proc/mounts", "disk0p4 /home efs rw 0 0"),
        ("cd /home && umount /home; cd /", "target is busy"),
        ("umount /home && mount home /home && ls /home", "guest"),
        ("mkdir -p /tmp/p2 && mount -t proc proc /tmp/p2 && awk 'END { print \"nr=\" NR }' /tmp/p2/loadavg", "nr=1"),
        ("umount /tmp/p2 && ls /tmp/p2 | awk 'END { print \"left=\" NR }'", "left=0"),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("mount home /mnt", "Operation not permitted"),
        ("exit", None),
        ("cd /tmp && mkdir -p ld/sub && echo through > ld/sub/f && ln -s ld/sub sl && ln -s nowhere dl; cd /", None),
        ("ls -l /tmp/sl", "sl -> ld/sub"),
        ("cat /tmp/sl/f | tr a-z A-Z", "THROUGH"),
        ("readlink /tmp/sl; readlink -f /tmp/sl/f", "/tmp/ld/sub/f"),
        ("cat /tmp/dl", "No such file or directory"),
        ("ln -s /tmp/lp1 /tmp/lp2; ln -s /tmp/lp2 /tmp/lp1; cat /tmp/lp1", "Too many levels of symbolic links"),
        ("test -h /tmp/sl && /bin/test -L /tmp/sl && [ -d /tmp/sl ] && echo \"both\"\" ways\"", "both ways"),
        ("find /tmp -type l | sort | paste -s -d,", "/tmp/dl,/tmp/lp1,/tmp/lp2,/tmp/sl"),
        ("cd /tmp && tar cf lk.tar sl && mkdir -p lx && tar xf lk.tar -C lx && readlink lx/sl; cd /", "ld/sub"),
        ("cp -r /tmp/ld /tmp/ld2 && ln -s sub/f /tmp/ld/fl && cp -r /tmp/ld /tmp/ld3 && ls -l /tmp/ld3/fl",
         "fl -> sub/f"),
        ("rm /tmp/sl && ls /tmp/ld/sub", "f"),
        ("file /tmp/dl", "broken symbolic link to nowhere"),
        ("ln /proc/uptime /proc/up2", "Operation not permitted"),
        ("mv /dev/null /dev/null2", "Operation not permitted"),
    ])

    # the manual: man, whatis, apropos over /usr/share/man
    interactive("manual", [
        ("man -w gunzip", "/usr/share/man/man1/gunzip.1"),
        ("man ls | head -1", "LS(1)"),
        ("man 2 read | grep -c 'RETURN VALUE'", "1"),
        ("man 3 printf | head -1", "PRINTF(3)"),
        ("man gunzip | head -1", "GZIP(1)"),
        ("whatis ls", "ls (1)"),
        ("apropos 'on-line manual'", "whatis (1)"),
        ("man nosuchpage", "No manual entry for nosuchpage"),
        ("man 5 ls", "No manual entry for ls in section 5"),
        ("man -a intro | grep -c '^INTRO('", "7"),
        ("MANWIDTH=40 man true | awk 'length > 40' | wc -l", "0"),
    ])

    interactive("toolchain and editors", [
        ("echo '#include <stdio.h>' > /tmp/h.c", None),
        ("echo 'int main(void) { printf(\"tcc says %d\", 6 * 7); puts(\"\"); return 0; }' >> /tmp/h.c",
         None),
        ("tcc -o /tmp/h /tmp/h.c && /tmp/h", "tcc says 42"),
        ("tcc -run /tmp/h.c | cat", "tcc says 42"),
        ("cd /usr/src && make bin/cat && bin/cat /etc/passwd; cd /", "guest:x:1000"),
        ("vi /tmp/v.txt", None, False), (b"ihello from vi", None, False), (b"\x1b", None, False),
        (b"yyp:s/vi/ex/\r", None, False), (b":wq\r", None),
        ("cat /tmp/v.txt", "hello from vi\r\nhello from ex"),
        ("emacs /tmp/e.txt", None, False), (b"hello from emacs", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("cat /tmp/e.txt", "hello from emacs"),
        # the debugger, on a program compiled with tcc -g
        ("echo 'int add(int a, int b)' > /tmp/d.c; echo '{' >> /tmp/d.c", None),
        ("echo '    return a + b;' >> /tmp/d.c; echo '}' >> /tmp/d.c", None),
        ("echo 'int main(void) { return add(2, 3) - 5; }' >> /tmp/d.c", None),
        ("tcc -g -o /tmp/d /tmp/d.c && db -batch -ex 'break add' -ex run -ex bt -ex finish -ex continue /tmp/d",
         "Breakpoint 1, add (a=2, b=3) at /tmp/d.c:3", False),
        (None, "#1  0x", False), (None, "Value returned is $1 = 5", False), (None, "exited normally"),
    ])

    # A Mac directory shared through virtio-9p, mounted on /mnt/host: the guest
    # reads what the Mac wrote, and the Mac sees what the guest wrote.
    share = os.path.join(build, "test-share")
    shutil.rmtree(share, ignore_errors=True)
    os.makedirs(os.path.join(share, "sub"))
    with open(os.path.join(share, "from-mac.txt"), "w") as f:
        f.write("made on the mac\n")
    with open(os.path.join(share, "gone.txt"), "w") as f:
        f.write("delete me\n")
    # hand-written assembly (macros, .irp, local labels, li, la, lr/sc, call)
    # for tcc's assembler, with a C caller
    for name in ("asmtest.S", "asmtest.c"):
        shutil.copy(os.path.join(ROOT, "tests", "guest", name), share)
    # The boot loader (boot/eboot.c) and kinstall: reboot and kinstall are for
    # root; without a kernel in the boot partition (/boot) eboot boots the one
    # in boot.old (/boot.old); with neither it says so and powers off. On a
    # disk of its own: this deletes the kernels.
    bootimg = os.path.join(build, "test-boot.img")
    shutil.copyfile(img, bootimg)
    interactive("boot loader, reboot", [
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("reboot", "Operation not permitted"),
        ("kinstall --rollback", "Permission denied"),
        ("exit", None),
        ("kinstall", "/boot.old/kernel.elf"),
        ("kinstall /bin/hello", "not a Eunuchs kernel"),
        ("kinstall /boot.old/kernel.elf", "in /boot/kernel.elf already"),
        ("kinstall --rollback", "(was in /boot.old/kernel.elf)"),
        ("rm /boot/kernel.elf && reboot", "eboot: boot:/kernel.elf: not found", False),
        (None, "eboot: loaded boot.old:/kernel.elf", False),
        (None, "Eunuchs 0.1 (riscv64)", False),
        (None, "root@eunuchs:/# ", False),
        ("rm /boot.old/kernel.elf && reboot", "eboot: no kernel to boot", False),
        (None, "eboot: powering off", False),
    ], image=bootimg)

    # shutdown, reboot and poweroff go through init (SIGUSR1/SIGUSR2): it
    # terminates every process (SIGKILL for those that ignore SIGHUP and
    # SIGTERM), syncs, and reboots or powers off. Only root may ask it.
    downimg = os.path.join(build, "test-shutdown.img")
    shutil.copyfile(img, downimg)
    interactive("shutdown", [
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("shutdown -r now", "you must be root"),
        ("kill -USR1 1", "Operation not permitted"),
        ("poweroff", "Operation not permitted"),
        ("exit", None),
        ("shutdown -x", "usage: shutdown"),
        ("shutdown -r 25:00", "bad time"),
        ("shutdown -r +5 back soon", "scheduled reboot at"),
        (None, "going down for reboot in 5 minutes!", False),
        ("shutdown now", "already pending"),
        ("shutdown -c", "has been cancelled"),
        ("shutdown -c", "no shutdown is pending"),
        ("sh -c \"trap '' HUP TERM; sleep 100000\" &", None),
        ("sleep 1", None),                  # so the trap is set before the signals come
        ("echo survives > /persist2.txt; shutdown -r now", "going down for reboot NOW", False),
        (None, "init: rebooting", False),
        (None, "init: killing the processes that are left", False, 15),
        (None, "Eunuchs 0.1 (riscv64)", False, 20),
        (None, "root@eunuchs:/# ", False, 20),
        ("cat /persist2.txt", "survives"),
        ("sleep 100000 &", None),
        ("poweroff", "init: powering off", False),
        (None, "power off requested by pid 1", False, 15),
    ], image=downimg)

    interactive("host share (9p)", [
        ("cat /mnt/host/from-mac.txt", "made on the mac"),
        ("echo made in eunuchs > /mnt/host/from-guest.txt && mkdir /mnt/host/d && "
         "mv /mnt/host/from-guest.txt /mnt/host/d/g.txt && ls /mnt/host/d", "g.txt"),
        ("cp /bin/cat /mnt/host/cat.bin && rm /mnt/host/gone.txt && chmod 600 /mnt/host/from-mac.txt", None),
        ("cd /mnt/host/sub && pwd; cd /", "/mnt/host/sub"),
        ("tcc -o /mnt/host/hello /usr/src/echod.c && ls -l /mnt/host/hello", "/mnt/host/hello"),
        # a second listing must not come from the first one's buffered entries
        ("mkdir -p /mnt/host/t/u && touch /mnt/host/t/keep1 /mnt/host/t/gone1 /mnt/host/t/u/f && "
         "ls /mnt/host/t > /dev/null && rm /mnt/host/t/gone1 && echo count=$(ls /mnt/host/t | grep -c one)",
         "count=0"),
        ("rm -rf /mnt/host/t && echo removed", "removed"),
        ("tcc -o /tmp/asmtest /mnt/host/asmtest.S /mnt/host/asmtest.c && /tmp/asmtest",
         "sum=55 shifts=f000000006064245 big=123456789abcdef0 table=4321 inc=42 call=20"),
    ], extra=["-fsdev", "local,id=hostfs,path=%s,security_model=none" % share,
              "-device", "virtio-9p-device,fsdev=hostfs,mount_tag=host"])
    t0 = time.time()
    problems = []
    try:
        if open(os.path.join(share, "d", "g.txt")).read() != "made in eunuchs\n":
            problems.append("d/g.txt has the wrong contents")
    except OSError as e:
        problems.append("d/g.txt: %s" % e)
    try:
        if open(os.path.join(share, "cat.bin"), "rb").read() != \
                open(os.path.join(a.programs, "cat"), "rb").read():
            problems.append("cat.bin differs from /bin/cat")
    except OSError as e:
        problems.append("cat.bin: %s" % e)
    if os.path.exists(os.path.join(share, "gone.txt")):
        problems.append("gone.txt was not removed")
    if os.path.exists(os.path.join(share, "from-mac.txt")) and \
            os.stat(os.path.join(share, "from-mac.txt")).st_mode & 0o777 != 0o600:
        problems.append("chmod did not reach the Mac")
    if os.path.exists(os.path.join(share, "t")):
        problems.append("rm -rf left t/ behind")
    if not os.path.exists(os.path.join(share, "hello")) or open(os.path.join(share, "hello"), "rb").read(4) != b"\x7fELF":
        problems.append("the program tcc built is missing")
    results.append(("host share, Mac side", not problems, time.time() - t0))
    print("  %-22s %s  (%.1fs)" % ("host share, Mac side", "ok" if not problems else "FAILED: " + "; ".join(problems),
                                   time.time() - t0), flush=True)

    # Networking through QEMU's user-mode network: ping, HTTP from the Mac,
    # UDP, 1 MiB each way with CRC checks; then with 5% packet loss (over
    # loopback, so our TCP is at both ends; and a short transfer from the Mac).
    network("network", "", net_basics)
    network("network, 5% loss", "net.drop=5", net_lossy)

    trace = os.path.join(build, "ktest-trace.bin")
    if os.path.exists(trace):
        subprocess.run([sys.executable, os.path.join(ROOT, "tools/trace/eutrace.py"), "perfetto",
                        trace, os.path.join(build, "ktest-trace.json")])

    failed = [n for n, ok, _ in results if not ok]
    print("%d stages, %d passed, %d failed%s" % (len(results), len(results) - len(failed),
                                                 len(failed), ": " + ", ".join(failed) if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
