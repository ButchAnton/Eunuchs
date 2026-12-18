#!/usr/bin/env python3
"""Run the full Eunuchs test scenario (make test).

Stages run against a scratch copy of the disk image, so build/fs.img is
untouched. Each stage's console output goes to build/test-logs/<stage>.log;
on failure the tail of the log is shown. Results also go to
build/test-results.json and build/test-results.xml (JUnit, for CI tools).

Every stage fails if the kernel reported a hung thread or a soft lockup
(the kernel tests provoke both on purpose, so not theirs), and no stage
may run longer than --stage-limit seconds.
"""
import argparse
import fnmatch
import json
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

# Kernel reports that fail any stage: the detectors found a stuck thread.
KERNEL_PROBLEMS = ["HUNG THREAD", "SOFT LOCKUP"]
# How long one stage may take in all (--stage-limit sets it).
STAGE_LIMIT = [900.0]


class Console:
    """Minimal expect: drive the guest's serial console."""

    def __init__(self, cmd, log):
        import select  # noqa: F401
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.buf = b""
        self.raw = b""          # undecoded tail: possibly the start of an escape sequence
        self.log = log
        self.deadline = time.time() + STAGE_LIMIT[0]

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
        end = min(time.time() + timeout, self.deadline)
        want = text.encode()
        while want not in self.buf:
            left = end - time.time()
            if left <= 0:
                if time.time() >= self.deadline:
                    raise TimeoutError("stage time limit (%d s) reached, expecting %r" %
                                       (STAGE_LIMIT[0], text))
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

    def login(self, timeout=20):
        """Multi-user boot: log in as root (no password) at the console."""
        self.expect("login: ", timeout)
        self.line("root")
        self.expect("root@eunuchs:/# ", timeout)

    def log_text(self):
        self.log.flush()
        return open(self.log.name).read()

    def close(self):
        self.p.kill()
        self.p.wait()


def main():
    ap = argparse.ArgumentParser()
    listing = "--list" in sys.argv
    ap.add_argument("--qemu", required=not listing, help="QEMU command without the disk")
    ap.add_argument("--image", required=not listing)
    ap.add_argument("--mkfs", required=not listing)
    ap.add_argument("--timeout", type=float, default=60, help="seconds a non-interactive boot may take")
    ap.add_argument("--stage-limit", type=float, default=900, help="seconds any one stage may take")
    ap.add_argument("--append", default="", help="extra kernel options for every boot")
    ap.add_argument("--only", default="", help="run just these stages (comma-separated names or "
                    "shell patterns such as 'network*')")
    ap.add_argument("--from", dest="start", default="", help="skip the stages before this one")
    ap.add_argument("--list", action="store_true", help="print the stage names and exit")
    ap.add_argument("--programs", default=os.path.join(ROOT, "build", "user", "stripped"),
                    help="the programs in the image (to compare files copied out of it)")
    a = ap.parse_args()
    STAGE_LIMIT[0] = a.stage_limit

    build = os.path.join(ROOT, "build")
    logs = os.path.join(build, "test-logs")
    os.makedirs(logs, exist_ok=True)
    img = os.path.join(build, "test-fs.img")
    if a.list:
        # Walk the scenario without running anything: every stage only
        # prints its name. (The setup between stages copies images and so
        # on, which is cheap; nothing boots.)
        a.qemu, a.mkfs = "true", "true"
        if not os.path.exists(img):
            open(img, "wb").close()
    else:
        shutil.copyfile(a.image, img)
    disk = ["-global", "virtio-mmio.force-legacy=false",
            "-drive", "file=%s,if=none,format=raw,id=hd0" % img,
            "-device", "virtio-blk-device,drive=hd0"]
    results = []        # (name, ok, seconds, problem, log path)

    def finish(name, t0, problems, logpath, tail=30, check_kernel=True):
        """Record a stage's result, print it, and on failure the end of its log."""
        out = open(logpath, errors="replace").read() if logpath and os.path.exists(logpath) else ""
        if check_kernel:
            problems = problems + ["kernel reported %r" % m for m in KERNEL_PROBLEMS if m in out]
        ok = not problems
        secs = time.time() - t0
        results.append((name, ok, secs, "; ".join(problems), logpath))
        print("  %-22s %s  (%.1fs)" % (name, "ok" if ok else "FAILED: " + "; ".join(problems), secs),
              flush=True)
        if not ok and out:
            print("    --- last lines of %s ---" % os.path.relpath(logpath, ROOT))
            for line in out.splitlines()[-tail:]:
                print("    " + line)
        return ok

    only = [p.strip() for p in a.only.split(",") if p.strip()]
    # With --only, a stage brings the stages it builds on (they run first,
    # in their usual place): what it checks was left by them.
    needs = {
        "fsck after tests": ["kernel+user tests"],
        "persistence": ["kernel+user tests"],
        "fsck (committed log)": ["crash after commit"],
        "recovery replays": ["crash after commit"],
        "fsck after replay": ["recovery replays"],
        "fsck (uncommitted)": ["crash before commit"],
        "recovery discards": ["crash before commit"],
        "fsck after stress": ["smp stress"],
        "fsck after small log": ["small log"],
        "host share, Mac side": ["host share (9p)"],
    }

    def matches(name):
        return any(fnmatch.fnmatchcase(name, p) for p in only)
    extra = set()
    todo = [n for n in needs if matches(n)]
    while todo:
        for n in needs.get(todo.pop(), []):
            if n not in extra:
                extra.add(n)
                todo.append(n)
    started = [not a.start]
    seen = []

    def skipped(name):
        """Is this stage left out (--only, --from)? With --list, every stage
        is, after printing its name."""
        seen.append(name)
        if a.list:
            print(name)
            return True
        if not started[0] and fnmatch.fnmatchcase(name, a.start):
            started[0] = True
        if not started[0]:
            return True
        return bool(only) and not matches(name) and name not in extra

    def stage(name, cmd, expect_rc=0, expect=(), forbid=(), check_kernel=True):
        if skipped(name):
            return True
        t0 = time.time()
        log = os.path.join(logs, name + ".log")
        try:
            p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=min(a.timeout, a.stage_limit))
            out, rc = p.stdout.decode("utf-8", "replace"), p.returncode
        except subprocess.TimeoutExpired as e:
            out = (e.stdout or b"").decode("utf-8", "replace") + "\n*** TIMEOUT\n"
            rc = "timeout"
            subprocess.run(["pkill", "-f", img], stderr=subprocess.DEVNULL)
        with open(log, "w") as f:
            f.write(out)
        problems = []
        if rc == "timeout" or (expect_rc is not None and rc != expect_rc):
            problems.append("exit status %s, expected %s" % (rc, expect_rc))
        problems += ["missing: %r" % m for m in expect if m not in out]
        problems += ["unexpected: %r" % m for m in forbid if m in out]
        return finish(name, t0, problems, log, check_kernel=check_kernel)

    qemu = shlex.split(a.qemu) + disk

    def boot(name, opts, image=None, **kw):
        cmd = qemu
        if image:
            cmd = [arg.replace("file=%s," % img, "file=%s," % image) for arg in qemu]
        return stage(name, cmd + ["-append", "panic=shutdown lockdep=panic %s %s" % (opts, a.append)], **kw)

    def fsck(name, image=None, **kw):
        return stage(name, [a.mkfs, "--check", image or img], **kw)

    def scratch(name):
        """A copy of the shared image for a stage that may damage it."""
        path = os.path.join(build, name)
        if not a.list:
            shutil.copyfile(img, path)
        return path

    def interactive(name, steps, extra=(), image=None, append="", single=False):
        """steps: (send, expect[, prompt[, timeout]]) tuples. send is a command
        line (then we wait for `expect` and the next prompt, unless
        prompt=False) or bytes for raw keys like ^C (sent after a short pause
        so the target is running). image: a disk of its own instead of the
        shared one. append: more kernel options; single: the boot is single-
        user (a root shell, no login)."""
        if skipped(name):
            return
        t0 = time.time()
        logpath = os.path.join(logs, name + ".log")
        cmd = qemu
        if image:
            cmd = [arg.replace("file=%s," % img, "file=%s," % image) for arg in qemu]
        with open(logpath, "w") as log:
            con = Console(cmd + list(extra) + ["-append", "panic=shutdown lockdep=panic %s %s" %
                                                (a.append, append)], log)
            problem = None
            send = None                         # (for the report if login fails)
            try:
                if single:
                    con.expect("root@eunuchs:/# ", 20)
                else:
                    con.login()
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
        finish(name, t0, [problem] if problem else [], logpath, tail=25)

    def free_port():
        import socket
        so = socket.socket()
        so.bind(("127.0.0.1", 0))
        port = so.getsockname()[1]
        so.close()
        return port

    def network(name, opts, script, image=None):
        """Boot with a NIC (QEMU user networking) whose guest ports 80, 5000,
        22 and UDP 7 are forwarded to free host ports; then run script(con,
        ports) against the console and the network. image: a disk of its own.
        Captures build/test-logs/<name>.pcap."""
        if skipped(name):
            return
        t0 = time.time()
        logpath = os.path.join(logs, name + ".log")
        ports = {"http": free_port(), "data": free_port(), "udp": free_port(), "ssh": free_port()}
        net = ["-netdev", "user,id=net0,hostfwd=tcp:127.0.0.1:%d-:80,hostfwd=tcp:127.0.0.1:%d-:5000,"
               "hostfwd=udp:127.0.0.1:%d-:7,hostfwd=tcp:127.0.0.1:%d-:22" %
               (ports["http"], ports["data"], ports["udp"], ports["ssh"]),
               "-device", "virtio-net-device,netdev=net0",
               "-object", "filter-dump,id=pcap0,netdev=net0,file=%s" %
               os.path.join(logs, "".join(c if c.isalnum() else "-" for c in name) + ".pcap")]
        cmdline = qemu
        if image:
            cmdline = [arg.replace("file=%s," % img, "file=%s," % image) for arg in qemu]
        with open(logpath, "w") as log:
            con = Console(cmdline + net + ["-append", "panic=shutdown lockdep=panic %s %s" %
                                        (opts, a.append)], log)
            problem = None
            try:
                con.login()
                script(con, ports)
            except Exception as e:
                problem = "%s: %s" % (type(e).__name__, e)
            con.close()
        finish(name, t0, [problem] if problem else [], logpath, tail=25)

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

    def ssh_interop(con, ports):
        import zlib
        work = os.path.join(build, "test-ssh")
        shutil.rmtree(work, ignore_errors=True)
        os.makedirs(work)
        key, kh = os.path.join(work, "key"), os.path.join(work, "known_hosts")
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "mac", "-f", key], check=True)
        pub = open(key + ".pub").read().split()
        mac_fp = subprocess.run(["ssh-keygen", "-l", "-f", key], capture_output=True, text=True).stdout.split()[1]
        askpass = os.path.join(work, "askpass")
        with open(askpass, "w") as f:
            f.write("#!/bin/sh\necho \"$PASS\"\n")
        os.chmod(askpass, 0o755)
        env = {k: v for k, v in os.environ.items() if k != "SSH_AUTH_SOCK"}
        env.update(SSH_ASKPASS=askpass, SSH_ASKPASS_REQUIRE="force", PASS="s3cret", DISPLAY=":0")

        def mac_ssh(args, user="root", data=None, extra=(), want_rc=0):
            argv = ["ssh", "-F", "/dev/null", "-p", str(ports["ssh"]), "-o", "UserKnownHostsFile=" + kh,
                    "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
                    "-o", "IdentitiesOnly=yes", "-i", key] + list(extra) + ["%s@127.0.0.1" % user] + list(args)
            r = subprocess.run(argv, input=data, capture_output=True, timeout=120, env=env)
            con.log.write("\n[harness: %s -> rc %d, %d+%d bytes]\n" % (args, r.returncode, len(r.stdout), len(r.stderr)))
            assert r.returncode == want_rc, "%s: rc %d, stderr %r" % (args, r.returncode, r.stderr[-200:])
            return r

        # the random device, fed by virtio-rng
        cmd(con, "dmesg | grep -c 'bytes from virtio-rng'", "1\r\n")
        cmd(con, "dd if=/dev/urandom bs=32 count=1 2>/dev/null | od -An -tx1 | wc -w", "32\r\n")
        con.line("passwd guest")
        con.expect("New password: ")
        con.line("s3cret")
        con.expect("Retype new password: ")
        cmd(con, "s3cret", "passwd: password updated")
        cmd(con, "mkdir -p /.ssh && echo '%s %s mac' > /.ssh/authorized_keys" % (pub[0], pub[1]))
        cmd(con, "sshd > /tmp/sshd.log 2>&1 & sleep 1; cat /tmp/sshd.log", "listening on port 22")
        cmd(con, "ssh-keygen -l -f /etc/ssh/ssh_host_ed25519_key", "(ED25519)")

        # the Mac's ssh: commands, exit status, stdout and stderr apart
        r = mac_ssh(["echo $((6*7)); id -u; exit 3"], want_rc=3)
        assert r.stdout == b"42\n0\n", "exec output %r" % r.stdout
        r = mac_ssh(["yes | head -1"])          # SIGPIPE is not left ignored
        assert r.stdout == b"y\n", "yes | head %r" % r.stdout
        r = mac_ssh(["echo out; echo err >&2"])
        assert (r.stdout, r.stderr) == (b"out\n", b"err\n"), "stdout/stderr %r %r" % (r.stdout, r.stderr)
        # the host key it learned is the one sshd made
        host_fp = subprocess.run(["ssh-keygen", "-l", "-f", kh], capture_output=True, text=True).stdout.split()[1]
        cmd(con, "ssh-keygen -l -f /etc/ssh/ssh_host_ed25519_key.pub", host_fp)
        # bulk data both ways (well past the channel windows)
        blob = os.urandom(600000)
        r = mac_ssh(["crc32"], data=blob)
        assert r.stdout.split()[0].decode() == "%08x" % zlib.crc32(blob), "crc32 of stdin %r" % r.stdout
        esh = open(os.path.join(build, "user", "stripped", "esh"), "rb").read()
        r = mac_ssh(["cat /bin/esh"])
        assert r.stdout == esh, "cat /bin/esh: %d bytes, not %d" % (len(r.stdout), len(esh))
        # passwords: guest's works, a wrong one and root's empty one don't
        r = mac_ssh(["id -un; pwd"], user="guest", extra=["-o", "PreferredAuthentications=password"])
        assert r.stdout == b"guest\n/home/guest\n", "password login %r" % r.stdout
        env["PASS"] = "wrong"
        mac_ssh(["true"], user="guest", extra=["-o", "PreferredAuthentications=password",
                                               "-o", "NumberOfPasswordPrompts=1"], want_rc=255)
        env["PASS"] = ""
        mac_ssh(["true"], user="root", extra=["-o", "PreferredAuthentications=password",
                                              "-o", "NumberOfPasswordPrompts=1"], want_rc=255)
        # a pty: a login session on ttyp0
        r = mac_ssh([], extra=["-tt"], data=b"tty; stty size\rexit\r")
        assert b"/dev/ttyp0" in r.stdout and b"24 80" in r.stdout, "pty session %r" % r.stdout[-300:]
        cmd(con, "sleep 1; echo n=$(who | grep -c ttyp)", "n=0")

        # a Mac private key read by our ssh-keygen and used by our client
        con.line("cat > /tmp/mk")
        time.sleep(1)
        for line in open(key).read().splitlines():
            con.line(line)
            time.sleep(0.1)
        time.sleep(0.5)
        con.send(b"\x04")
        con.expect("@eunuchs:")
        cmd(con, "ssh-keygen -y -f /tmp/mk", pub[1])
        cmd(con, "ssh-keygen -l -f /tmp/mk", mac_fp)
        cmd(con, "ssh -i /tmp/mk -o StrictHostKeyChecking=accept-new localhost 'echo loop=$((2+3))'; echo rc=$?",
            "loop=5")
        cmd(con, "grep -c '^localhost ssh-ed25519 ' /.ssh/known_hosts", "1\r\n")
        # our keys: ssh-keygen, then the default identity
        cmd(con, "ssh-keygen -q -N '' -f /.ssh/id_ed25519 && cat /.ssh/id_ed25519.pub >> /.ssh/authorized_keys")
        cmd(con, "ssh localhost 'exit 7'; echo rc=$?", "rc=7")
        cmd(con, "ssh -o StrictHostKeyChecking=yes -o UserKnownHostsFile=/tmp/none localhost true; echo rc=$?",
            "rc=255")
        # an interactive session with a password, a resize and ~.
        con.line("ssh guest@localhost")
        con.expect("password: ", 20)
        con.line("s3cret")
        con.expect("guest@eunuchs:~% ", 20)
        con.line("stty size")
        con.expect("guest@eunuchs:~% ")
        con.send(b"\x1b[8;31;95t")
        time.sleep(1)
        con.line("stty size")
        con.expect("31 95")
        con.expect("guest@eunuchs:~% ")
        con.send(b"\r~.")
        con.expect("Connection to localhost closed.")
        con.expect("@eunuchs:", 10)
        cmd(con, "stty sane; sleep 1; echo n=$(who | grep -c ttyp)", "n=0")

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

    if not a.list:
        print("Eunuchs test scenario (logs in build/test-logs):")
    boot("kernel+user tests", "ktest utest tracedump=build/ktest-trace.bin",
         expect=["KTEST RESULT: PASS", "UTEST RESULT: PASS"], forbid=["filesystem error"],
         check_kernel=False)    # (its detector tests report a hung thread and a soft lockup)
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
    # The same load with the log cut to one operation's worth (fs.logsize=):
    # operations queue for log space and every few blocks make a commit.
    smallimg = scratch("test-smalllog.img")
    boot("small log", "fs.logsize=1 utest=stress", image=smallimg,
         expect=["of the 64 log blocks (fs.logsize=)", "STRESS RESULT: PASS", "UTEST RESULT: PASS"],
         forbid=["LOCKDEP", "filesystem error"])
    fsck("fsck after small log", image=smallimg, expect=["clean"], forbid=["note: log holds"])
    # Boot-wide fault injection: every user process but init sees failed
    # allocations and disk I/O from boot on while the stress load runs. The
    # load may fail; the kernel must not panic, hang or leak a lock, and must
    # get to the end.
    # (Disk reads don't fail, or few programs could even start; writes do,
    # and the first failed commit makes the filesystem read-only. A boot
    # whose utests can't even start is tried again.)
    def faultboot(name, opts, tries=4):
        if skipped(name):
            return
        t0 = time.time()
        logpath = os.path.join(logs, name + ".log")
        problems, ran = [], False
        with open(logpath, "w") as log:
            for attempt in range(tries):
                image = scratch("test-faultboot.img")
                cmd = [arg.replace("file=%s," % img, "file=%s," % image) for arg in qemu]
                cmd += ["-append", "panic=shutdown lockdep=panic %s %s" % (opts, a.append)]
                try:
                    out = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                         stderr=subprocess.STDOUT,
                                         timeout=min(a.timeout, a.stage_limit)).stdout
                    out = out.decode("utf-8", "replace")
                except subprocess.TimeoutExpired as e:
                    out = (e.stdout or b"").decode("utf-8", "replace") + "\n*** TIMEOUT\n"
                    subprocess.run(["pkill", "-f", image], stderr=subprocess.DEVNULL)
                    problems.append("timeout")
                log.write("=== boot %d\n%s" % (attempt + 1, out))
                problems += ["%r" % m for m in ("KERNEL PANIC", "LOCKDEP") if m in out]
                if "user tests finished with status" not in out and "timeout" not in problems:
                    problems.append("the boot did not get to the end")
                if problems or "FAULT LOAD RAN" in out:
                    ran = "FAULT LOAD RAN" in out
                    break
        if not problems and not ran:
            problems.append("the load never started in %d boots" % tries)
        finish(name, t0, problems, logpath)

    faultboot("boot-wide faults", "kmalloc.fail=1 page.fail=1 blkw.fail=5 utest=faultload:5", tries=10)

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
        ("ps -ef", "console  00:00:00 -esh"),              # cmdline from /proc/<pid>/cmdline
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
        # long example lines are folded, not cut off; the default leaves a margin
        ("MANWIDTH=44 man strace | awk 'length > 44' | wc -l", "0"),
        ("MANWIDTH=44 man strace | grep -c '^ *(No such file or directory)'", "1"),
        ("man stat | awk '{ if (length > n) n = length } END { print \"widest\", n }'", "widest 78"),
    ])

    # fixes to the text tools: awk (NULs from printf, unreadable files, regex
    # RS and RT), xxd (-b, -g 0, -r patching), tr, sort, uniq, sed (y escapes,
    # t after n/N, F e v), diff (-r headers, -B) and bc
    interactive("text tool fixes", [
        ("awk 'BEGIN { printf \"a%cb[%-3c]\\n\", 0, 0 }' | tr '\\0' Z", "aZb[Z  ]"),
        ("awk 'END { print \"lines\", NR }' /nonexist /etc/passwd; echo rc=$?", "lines 2\r\nrc=2"),
        ("printf 'a1b22c333d' | awk -v RS='[0-9]+' '{ printf \"%s<%s>\", $0, RT } END { print \"\" }'",
         "a<1>b<22>c<333>d<>"),
        ("printf 'AB' | xxd -b", "00000000: 01000001 01000010"),
        ("printf 'hi\\n' | xxd -g 0", "00000000: 68690a"),
        ("printf 'abcdef' > /tmp/xp; echo '00000002: 5859' | xxd -r - /tmp/xp; cat /tmp/xp; echo", "abXYef"),
        ("printf 'a b c\\n' | tr ' ' '[\\n*]' | paste -s -d,", "a,b,c"),
        ("echo abcd | tr abcd '[x*]D'; echo abc | tr abc 'X[y*]Z'", "xxxD\r\nXyZ"),
        ("printf ' b\\na\\n  c\\n' | sort -b | paste -s -d:", "a: b:  c"),
        ("printf 'B 1\\nb 2\\nA 3\\nb 4\\n' | sort -f -u -k1,1 | paste -s -d,", "A 3,B 1"),
        ("echo \"[$(printf 'a\\na\\nb\\n' | uniq -d -u)]\"", "[]"),
        ("printf 'a\\tb\\n' | sed 'y/\\t/_/'", "a_b"),
        ("printf 'x\\ny\\n' | sed 's/x/X/;N;t;s/$/ no-t/'", "X\r\ny no-t"),
        ("cd /etc; sed -n '$F' pass?d; cd /", "passwd\r\n"),
        ("echo 'echo exe''cuted' | sed e", "executed"),
        ("echo x | sed '1e echo be''fore'", "before\r\nx"),
        ("echo ok | sed 'v 4.2' | sed 's/ok/vers&/'", "versok"),
        ("mkdir -p /tmp/dr1 /tmp/dr2; echo a > /tmp/dr1/f; echo b > /tmp/dr2/f; diff -r -U 0 /tmp/dr1 /tmp/dr2",
         "diff -r -U 0 /tmp/dr1/f /tmp/dr2/f"),
        ("printf 'a\\nb\\n' > /tmp/bl1; printf 'a\\n  \\nb\\n' > /tmp/bl2; diff -B /tmp/bl1 /tmp/bl2", "1a2"),
        ("diff -B -w /tmp/bl1 /tmp/bl2; echo rc=$?", "rc=0"),
        ("echo '(x = 7*6)' | bc", "42"),
        ("printf 'if (0) {\\n 1\\n}\\nelse {\\n 600+66\\n}\\n' | bc", "666"),
        ("echo '1A; A; ibase=8; 19' | bc | paste -s -d,", "19,10,15"),
        ("echo 'length(0) + 100' | bc", "101"),
        ("echo 'l(-1)' | bc -l 2>&1 >/dev/null", "bc: l() of a non-positive number"),
    ])

    # eutils and the process tools: symbolic chmod, chown with groups, wc
    # names and totals, yes stopping on a write error, id from /etc/passwd
    # and /etc/group, every signal name in kill, env's options and statuses,
    # tail -n 0 and +N, usage messages, mv into a directory and across
    # filesystems, profile/stress usage on stderr, ps -p -1, top's euid and -o,
    # grep's exit status 2
    interactive("command fixes", [
        ("touch /tmp/cf; chmod 600 /tmp/cf; chmod u+x,g=u,o+r /tmp/cf; stat /tmp/cf", "mode 774"),
        ("chmod u+q /tmp/cf; echo rc=$?", "invalid mode: 'u+q'\r\nrc=1"),
        ("chmod 75x /tmp/cf || stat /tmp/cf", "mode 774"),
        ("umask 077; chmod 0 /tmp/cf; chmod +r /tmp/cf; umask 022; stat /tmp/cf", "mode 400"),
        ("chmod a=rx,u+w,-x /tmp/cf; stat /tmp/cf", "mode 644"),
        ("mkdir -p /tmp/cr/d && touch /tmp/cr/d/f && chmod -R go-rwx /tmp/cr && ls -l /tmp/cr/d", "-rw------- 1 root"),
        ("chmod -R a+X /tmp/cr && ls -ld /tmp/cr/d", "drwx--x--x "),
        ("chmod 755", "usage: chmod"),
        ("chown guest:guest /tmp/cf && ls -l /tmp/cf", "guest guest 0"),
        ("chown root: /tmp/cf && ls -l /tmp/cf", "root root 0"),
        ("chown :guest /tmp/cf && ls -l /tmp/cf", "root guest 0"),
        ("chown -R 1000:0 /tmp/cr && ls -l /tmp/cr/d", "guest root 0"),
        ("chown root:nogroup /tmp/cf", "invalid group: 'nogroup'"),
        ("chown root", "usage: chown"),
        ("printf 'ab\\ncd\\n' > /tmp/w1; echo é > /tmp/w2; wc /tmp/w1 /tmp/w2",
         "      1       1       3 /tmp/w2\r\n      3       3       9 total"),
        ("wc -m /tmp/w2; wc -lc < /tmp/w1", "      2 /tmp/w2\r\n      2       6\r\n"),
        ("wc -x /tmp/w1; echo rc=$?", "unknown option -x\r\nusage: wc"),
        ("yes a b | head -2 | paste -s -d,", "a b,a b"),
        ("/bin/sh -c \"trap '' PIPE; yes | head -1\"", "yes: standard output: Broken pipe"),
        ("id", "uid=0(root) gid=0(root) groups=0(root)\r\n"),
        ("cp /etc/group /tmp/group.save; echo staff:x:50:guest >> /etc/group; id guest; id -Gn guest; "
         "cp /tmp/group.save /etc/group", "uid=1000(guest) gid=1000(guest) groups=1000(guest),50(staff)\r\nguest staff"),
        ("cp /bin/eutils /tmp/id && cp /bin/top /tmp/top && chmod u+s /tmp/id /tmp/top", None),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("/tmp/id", "uid=1000(guest) gid=1000(guest) euid=0(root) groups=1000(guest)"),
        ("/tmp/top -b -n 1 | awk '/\\/tmp\\/top -b/ { print \"user:\" toupper($2) }'", "user:ROOT"),
        ("exit", None),
        ("/bin/kill -l | tail -1", "28 WINCH  Window changed"),
        ("/bin/kill -l 6 TTIN 137 | paste -s -d,", "ABRT,21,KILL"),
        ("sh -c 'sleep 5 & /bin/kill -WINCH $!; /bin/kill -s sigbus $!; echo sent=$?'", "sent=0"),
        ("/bin/kill -FOO 1", "unknown signal -FOO"),
        ("env -i A=1 B=2 env | paste -s -d+", "A=1+B=2"),
        ("env -u HOME env | grep -c ^HOME=", "\r\n0\r\n"),
        ("env nosuchcmd; echo rc=$?", "rc=127"),
        ("env /etc/passwd; echo rc=$?", "rc=126"),
        ("seq 5 | tail -n 0 | wc -l; seq 5 | head -n 0 | wc -l", "      0\r\n      0\r\n"),
        ("seq 5 | tail -n +4 | paste -s -d,; seq 5 | head -n2 | paste -s -d:", "4,5\r\n1:2"),
        ("tail -n x /etc/passwd", "invalid number of lines"),
        ("mv /tmp/cf", "usage: mv"),
        ("cd /tmp && touch m1 m2 && mkdir -p md && mv m1 m2 md && ls md | paste -s -d,; cd /", "m1,m2"),
        ("echo across > /tmp/xd && mv /tmp/xd /home/xd && tr a-z A-Z < /home/xd; test -e /tmp/xd || echo gone; "
         "rm /home/xd", "ACROSS\r\ngone"),
        ("profile run nosuchcmd; echo rc=$?", "rc=127"),
        ("profile run nosuchcmd 2>&1 | tr a-z A-Z", "NOSUCHCMD: NO SUCH FILE"),
        ("profile bogus > /dev/null", "usage: profile"),
        ("stress -x > /dev/null", "usage: stress"),
        ("ps -p -1; echo rc=$?", "-1: not a process or session id\r\nrc=1"),
        ("top -o bogus", "unknown sort field 'bogus'"),
        ("grep root /etc/passwd /nonexist; echo rc=$?", "No such file or directory\r\nrc=2"),
        ("grep -q root /etc/passwd /nonexist; echo rc=$?", "rc=0"),
        ("grep -s root /nonexist; echo rc=$?", "rc=2"),
        ("grep -s root /nonexist 2>&1 | wc -c", "      0\r\n"),
    ])

    # kinstall, ifconfig, ping, shutdown, netstat, vmstat and the daemons
    # (httpd, echod, rshd) over the loopback interface. On a disk of its own
    # (kinstall writes the kernels) with a NIC (ifconfig eth0); kinstall -r
    # last, since it reboots through init.
    adminimg = os.path.join(build, "test-admin.img")
    shutil.copyfile(img, adminimg)
    get = "printf '%s /%s HTTP/1.0\\r\\n\\r\\n' | nc localhost 8000"
    interactive("admin and daemon fixes", [
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("kinstall --rollback", "kinstall: must be root"),
        ("ifconfig lo", "inet 127.0.0.1"),
        ("httpd 2>&1 | tr a-z A-Z", "HTTPD: PORT 80:"),
        ("echod 2>&1 | tr a-z A-Z", "ECHOD: PORT 7:"),
        ("rshd 2>&1 | tr a-z A-Z", "RSHD: PORT 514:"),
        ("exit", None),
        # kinstall: --rollback refuses a non-kernel and leaves no .new files
        ("cp /bin/hello /boot.old/kernel.elf && kinstall --rollback; echo rc=$?", "not rolling back", False),
        (None, "rc=1"),
        ("cp /boot/kernel.elf /boot.old/kernel.elf && kinstall --rollback", "(was in /boot.old/kernel.elf)"),
        ("echo n=$(ls /boot /boot.old | grep -c new)", "n=0"),
        # ifconfig: errors change nothing, go to stderr, and fail
        ("ifconfig lo 1.2.3; echo rc=$?", "bad address 1.2.3", False), (None, "rc=1"),
        ("ifconfig lo netmask; echo rc=$?", "netmask needs an address", False), (None, "rc=2"),
        ("ifconfig eth0 10.0.2.99 gw bogus; ifconfig eth0", "bad address bogus", False),
        (None, "inet 10.0.2.15"),
        ("ifconfig nosuch 2>&1 >/dev/null | tr a-z A-Z", "NO INTERFACE NOSUCH"),
        # ping: seconds, until ^C (with the statistics), errors on stderr
        ("ping -c 3 -i 0.2 localhost", "3 packets transmitted, 3 received, 0% packet loss"),
        ("ping localhost", "icmp_seq=3", False),
        (b"\x03", "packets transmitted"),
        ("ping -i 5ms localhost 2>&1 | tr a-z A-Z", "BAD VALUE FOR -I: 5MS"),
        ("ping -c 1 nosuchhost 2>&1 >/dev/null | tr a-z A-Z", "UNKNOWN HOST NOSUCHHOST"),
        # shutdown: -P in the usage; a delayed -k can be cancelled
        ("shutdown -x 2>&1 | tr P Q", "-p | -Q]"),
        ("shutdown -k +5 just testing", "warning of a power off at"),
        ("shutdown -c", "has been cancelled"),
        ("shutdown -c", "no shutdown is pending"),
        # vmstat: user and system time from /proc/stat; si/so in KiB/s
        ("grep cpu0 /proc/stat", "system_ms"),
        ("awk '/^cpu[0-9]/ { u += $5 } END { print \"user\" \"-\" (u > 0 ? \"ok\" : \"none\") }' /proc/stat",
         "user-ok"),
        ("vmstat 1 2", "us  sy  id"),
        ("vmstat 1 2 | awk '{ if (length > n) n = length } END { print \"widest\", n }'", "widest 71"),
        ("vmstat -w 1 1", "-swap (KiB/s)-"),
        ("top -b -n 1 | head -5", "CPU0"),
        # httpd: streaming, HEAD, symbolic links, .. components, an empty path
        ("httpd -p 8000 &", "serving /www on port 8000", False),
        ("echo n=$(netstat -t | grep -c :8000)", "n=0"),
        ("netstat -at | grep :8000", "LISTEN"),
        ("netstat -l | grep :8000", "LISTEN"),
        ("netstat -x; echo rc=$?", "unknown option -x", False), (None, "rc=2"),
        ("netstat tu; echo rc=$?", "rc=2"),
        ("netstat -N", "ARP table:"),
        ("netstat -r", "Genmask"),
        ("dd if=/dev/zero of=/www/big bs=1024 count=100 2>/dev/null; "
         "echo got $(%s | wc -c)" % (get % ("GET", "big")), "got 1025"),
        (get % ("HEAD", "big") + " | grep Length", "Content-Length: 102400"),
        ("echo got $(%s | wc -c | awk '{ print ($1 < 1000 ? \"head\" \"ers\" : \"body\") }')" %
         (get % ("HEAD", "big")), "got headers"),
        ("echo n=$(%s | grep -c found)" % (get % ("HEAD", "nosuch")), "n=0"),
        ("echo n=$(%s | grep -c '<li>')" % (get % ("HEAD", "proc/")), "n=0"),
        (get % ("GET", "proc/") + " | grep meminfo", "<a href=\"/proc/meminfo\">"),
        ("printf 'GET  HTTP/1.0\\r\\n\\r\\n' | nc localhost 8000", "400 Bad Request"),
        ("echo dotdot > /www/a..b; " + get % ("GET", "a..b"), "200 OK"),
        (get % ("GET", "x/../index.html"), "403 Forbidden"),
        ("ln -s /etc /www/etc; " + get % ("GET", "etc/passwd"), "403 Forbidden"),
        ("ln -s index.html /www/home.html; " + get % ("GET", "home.html"), "200 OK"),
        # echod logs each connection
        ("echod -p 7007 &", "echoing on tcp and udp port 7007", False),
        ("echo hi | nc localhost 7007", "echod: tcp connection from 127.0.0.1"),
        ("kinstall -r /boot/kernel.elf", "init: rebooting", False),
        (None, "Eunuchs 0.1 (riscv64)", False, 30),
        (None, "login: ", False, 30), ("root", "root@eunuchs:/# ", False),
    ], extra=["-netdev", "user,id=net0", "-device", "virtio-net-device,netdev=net0"], image=adminimg)

    # Fixes to esh, edit, db and tcc: exec's options, declaration builtins
    # after an assignment, jobs on stdout, $0 after -c, FILE:LINE errors in
    # sourced files, [[ -k ]] and [[ -N ]], a script without #!, vi's counted
    # inserts and :w FILE (a copy), db --help, -x FILE and repeated aliases,
    # tcc's -lm and -pthread. Expected text never appears in the command.
    interactive("shell and tool fixes", [
        ("n=fake; esh -c \"exec -a ${n}name cat /proc/self/cmdline\" | tr '\\0' ' '; echo",
         "fakename /proc/self/cmdline"),
        ("esh -c 'exec -l cat /proc/self/cmdline' | tr '\\0' :", "-cat:/proc/self/cmdline:"),
        ("X=5 esh -c 'Y=6 exec -c env' | wc -l", "      1\r\n"),
        ("esh -c 'exec -q ls'; echo rc=$?", "bad option: -q\r\nrc=1"),
        ("X=1 export Y=2$((3)); echo Y=$Y X=$X.; env | grep -c '^Y=23'", "Y=23 X=.\r\n1\r\n"),
        ("f() { X=3 local y=4$((5)); echo y=$y X=$X.; }; f; echo after=$y.", "y=45 X=.\r\nafter=."),
        ("sleep 30 &", "[1] "),
        ("jobs -p | wc -l", "      1\r\n"),
        ("jobs | tr a-z A-Z", "[1]  + RUNNING    SLEEP 30"),
        ("kill %1", "terminated  sleep 30"),
        ("esh -c 'echo zero=$0 one=$1' -x -y", "zero=-x one=-y"),
        ("echo 'nosuchcmd$((1))' > /tmp/rc.sh; source /tmp/rc.sh", "rc.sh:1: command not found: nosuchcmd1"),
        ("touch /tmp/stk; chmod 1777 /tmp/stk; [[ -k /tmp/stk && ! -k /etc/passwd ]] && echo k=$((1+1))",
         "k=2"),
        ("[[ -N /etc/passwd && ! -N /nonexistent ]] && echo n=$((2+2))", "n=4"),
        ("echo 'echo noshebang$((7))' > /tmp/ns; chmod 755 /tmp/ns; /tmp/ns", "noshebang7"),
        ("echo base > /tmp/vc.txt", None),
        ("vi /tmp/vc.txt", None, False), (b"3iab\x1b", None, False), (b"2oxy\x1b", None, False),
        (b":w /tmp/vc2.txt\r", None, False), (b":wq\r", None),
        ("cat /tmp/vc.txt /tmp/vc2.txt", "abababbase\r\nxy\r\nxy\r\nabababbase\r\nxy\r\nxy\r\n"),
        ("db --help > /tmp/dbh; echo rc=$?; grep -c 'repeats' /tmp/dbh", "rc=0\r\n1\r\n"),
        ("printf 'echo from%s\\n' file > /tmp/dbx; db -batch -x /tmp/dbx /bin/true", "fromfile"),
        ("printf 'int c(void) { return 1; }\\nint b(void) { return c() + 1; }\\n' > /tmp/f.c", None),
        ("echo 'int main(void) { return b() - 2; }' >> /tmp/f.c", None),
        ("tcc -g -o /tmp/f /tmp/f.c && printf 'break c\\nrun\\nfin\\n\\nquit\\n' | db /tmp/f",
         "Value returned is $2 = 2"),
        ("echo '#include <math.h>' > /tmp/m.c", None),
        ("echo 'int main(void) { return (int)sqrt(49.0) - 7; }' >> /tmp/m.c", None),
        ("tcc -o /tmp/m /tmp/m.c -lm -pthread && /tmp/m && echo math=ok$((1))", "math=ok1"),
        ("tcc -h | grep 'dwarf runtime'", "debug info (version 5)"),
    ])

    interactive("libc fixes", [
        # sleep is in unistd.h; sig_atomic_t, EWOULDBLOCK, ENOTSUP and EDOM exist
        ("echo '#include <unistd.h>' > /tmp/u.c; echo '#include <signal.h>' >> /tmp/u.c", None),
        ("echo '#include <errno.h>' >> /tmp/u.c", None),
        ("echo 'sig_atomic_t f = EWOULDBLOCK + ENOTSUP + EDOM;' >> /tmp/u.c", None),
        ("echo 'int main(void) { return sleep(0) + f - 11 - 95 - 33; }' >> /tmp/u.c", None),
        ("tcc -Wall -Werror -o /tmp/u /tmp/u.c && /tmp/u && printf 'unistd %s\\n' ok", "unistd ok"),
        # ttyname names the device the descriptor is open on
        ("cd /dev; tty < tty0; tty < null; cd /", "/dev/tty0\r\nnot a tty"),
    ])

    # fixes to the file and system tools: mktemp with short templates,
    # truncate and dd errors, chgrp -R and links, realpath of missing paths,
    # seq -f, pkill/pgrep/killall/nohup options, ls modes and --hide, find,
    # xargs, tar modes and -v, gzip, nc, mount/umount, and make (::, $+,
    # overriding recipes, command-line variables in sub-makes, .DEFAULT,
    # define, call, eval)
    interactive("file and system tool fixes", [
        ("f=$(mktemp /tmp/mtXXX) && [ -f $f ] && echo len=${#f}", "len=10"),
        ("u=$(mktemp -u /tmp/mqXXX); echo ulen=${#u}", "ulen=10"),
        ("truncate -s '' /tmp/tr1; echo t1=$?", "t1=1"),
        ("truncate; echo t2=$?", "t2=1"),
        ("truncate -s 0 /etc/passwd/x; echo t3=$?", "t3=1"),
        ("timeout 5 dd if=/tmp of=/dev/null conv=noerror 2>&1 | grep 'records in'", "0+16 records in"),
        ("mkdir -p /tmp/cg/d && ln -s .. /tmp/cg/d/up && chgrp -R guest /tmp/cg; echo cg=$?", "cg=0"),
        ("find /tmp/cg/d -maxdepth 0 -printf '%g'; echo", "guest\r\n"),
        ("mkdir -p /tmp/rp/real && ln -s /tmp/rp/real /tmp/rp/ln && realpath -m /tmp/rp/ln/miss/x",
         "/tmp/rp/real/miss/x"),
        ("readlink -f /tmp/rp/ln/new", "/tmp/rp/real/new"),
        ("realpath /tmp/rp/ln/a/b; echo r=$?", "r=1"),
        ("seq -f '%d' 3; echo s=$?", "exactly one floating-point conversion"),
        ("seq -f 'n=%.1f%%' 2 3 | paste -s -d,", "n=2.0%,n=3.0%"),
        ("sleep 1000 &", None),
        ("echo killed=$(pkill -c sleep)", "killed=1"),
        ("sleep 0.2; pgrep sleep; echo pg=$?", "pg=1"),
        ("pgrep -e sh; echo pe=$?", "pe=2"),
        ("killall -z foo", "unknown option -z"),
        ("nohup --", "usage: nohup"),
        ("mkdir -p /tmp/st /tmp/st2 && chmod 1777 /tmp/st && chmod 1770 /tmp/st2 && ls -ld /tmp/st /tmp/st2 | cut -c1-10 | paste -s -d,",
         "drwxrwxrwt,drwxrwx--T"),
        ("ls --color=always -d /tmp/st | tr '\\033' E", "E[30;42m/tmp/st"),
        ("mkdir -p /tmp/hd && touch /tmp/hd/a.o /tmp/hd/b.c && ls -A --hide='*.o' /tmp/hd | paste -s -d,", "a.o,b.c"),
        ("ls --hide='*.o' /tmp/hd | paste -s -d:", "\r\nb.c\r\n"),
        ("find /tmp -size 3q", "invalid -size unit"),
        ("find /tmp/rp/ln -ls", " -> /tmp/rp/real"),
        ("echo aaaaaaaaaa | xargs -x -s 8 echo; echo x=$?", "x=1"),
        ("printf 'a\\nb\\n' | xargs -n1 nosuchcmd; echo x2=$?", "x2=127"),
        ("printf 'a\\nb\\n' | xargs -n1 nosuchcmd 2>&1 | awk 'END { print \"errs=\" NR }'", "errs=1"),
        ("echo q | xargs -i echo '<{}>'", "<q>"),
        ("printf 'a b\\nc\\n' | xargs -l echo | paste -s -d,", "a b,c"),
        ("cd /tmp && touch su.f && chmod 4755 su.f && tar cf su.tar su.f && mkdir -p rx && tar xf su.tar -C rx && ls -l rx/su.f; cd /",
         "-rwsr-xr-x"),
        ("cd /tmp && tar cvf /tmp/v.tar su.f 2>/dev/null | tr a-z A-Z; cd /", "SU.F"),
        ("cd /tmp && echo zz > orig.txt && gzip orig.txt && mv orig.txt.gz renamed.gz && gunzip -N renamed.gz && tr z Q < orig.txt; cd /",
         "QQ"),
        ("cd /tmp && ln -s orig.txt lnk && gzip lnk; echo g=$?; cd /", "g=2"),
        ("cd /tmp && ln orig.txt hl && gzip hl; echo g2=$?; cd /", "has 1 other link -- unchanged"),
        ("cd /tmp && gzip -q hl; echo g3=$?; cd /", "g3=2"),
        ("nc 2>&1 >/dev/null | tr a-z A-Z", "USAGE: NC"),
        ("(sleep 1; echo hi | nc -u localhost 7123) & printf 'rep%sly\\n' x | timeout 5 nc -lu 7123; sleep 2",
         "repxly", True, 15),
        ("mkdir -p /tmp/m1 && mount -o nosuid proc /tmp/m1; echo mo=$?", "unsupported option 'nosuid'"),
        ("mkdir -p /tmp/m2 && mount -t proc proc /tmp/m1 && mount -t proc proc /tmp/m2 && umount proc", "mounted on several directories"),
        ("umount /tmp/m1 /tmp/m2; echo um=$?", "um=0"),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("cd /tmp && mkdir -p gx && tar xf su.tar -C gx && ls -l gx/su.f; cd", "-rwxr-xr-x"),
        ("pkill -0 -x init; echo pk=$?", "pk=1"),
        ("exit", None),
        ("mkdir -p /tmp/mkd && cd /tmp/mkd && printf 'o:: a\\n\\t@echo dc:$?\\no:: b\\n\\t@echo dc:$?\\n' > mk1; cd /", None),
        ("cd /tmp/mkd && touch a b && sleep 1 && touch o && sleep 1 && touch b && make -f mk1 | paste -s -d,; cd /", "\r\ndc:b\r\n"),
        ("printf 'd: p p q\\n\\t@echo \"[$+] [$^]\"\\np q:\\n\\t@:\\n' > /tmp/mk2 && make -f /tmp/mk2", "[p p q] [p q]"),
        ("printf 'r:\\n\\t@echo old\\nr:\\n\\t@echo new-$@\\n' > /tmp/mk3 && make -f /tmp/mk3", "overriding recipe for target 'r'"),
        ("make -f /tmp/mk3 2>/dev/null", "\r\nnew-r\r\n"),
        ("printf 'V = mk\\nall:\\n\\t@echo top=$(V)\\n\\t@$(MAKE) -f /tmp/mk5\\n' > /tmp/mk4", None),
        ("printf 'V = sub\\nall:\\n\\t@echo sub=$(V) flags=$(MAKEFLAGS)\\n' > /tmp/mk5", None),
        ("make -s -f /tmp/mk4 V=cl", "sub=cl flags=s -- V=cl"),
        ("printf 'all: nofile\\n.DEFAULT:\\n\\t@echo made-by-default $@\\n' > /tmp/mk6 && make -f /tmp/mk6",
         "made-by-default nofile"),
        ("printf 'define T\\n$(1):\\n\\t@echo built-$$@\\nendef\\n$(eval $(call T,zz))\\n' > /tmp/mk7", None),
        ("printf 'say = <$(1)|$(2)>\\nall: zz\\n\\t@echo \"$(call say,a,b)\"\\n' >> /tmp/mk7 && make -f /tmp/mk7 all",
         "built-zz\r\n<a|b>"),
    ])

    # Kernel file system, exec and boot-option fixes. Boot options: noswap and
    # noasid are known options, and the words after "--" are init's arguments.
    boot("boot options", "noswap noasid init=/bin/init -- -1 /bin/poweroff",
         expect=["swap: off (noswap)", "ASIDs off (noasid)", "running /bin/poweroff once",
                 "init: powering off"],
         forbid=["unknown boot option"])
    # tests/guest/fsfix.c (from a 9p share) checks O_NONBLOCK on pipes and the
    # terminal, 59-byte names in readdir, getdents64 with a tiny buffer, deep
    # getcwd, ctime updates, #! scripts, fstat of a socket, dup3 flags, mount
    # over / and rmdir /, overlong symlink targets and trailing slashes.
    fsfix_share = os.path.join(build, "test-fsfix")
    shutil.rmtree(fsfix_share, ignore_errors=True)
    os.makedirs(fsfix_share)
    shutil.copy(os.path.join(ROOT, "tests", "guest", "fsfix.c"), fsfix_share)
    longdir = "/tmp/fsfixmnt/" + "/".join(["m" * 30] * 3)    # 106 bytes
    interactive("kernel fs fixes", [
        ("tcc -o /tmp/fsfix /mnt/host/fsfix.c && /tmp/fsfix", "FSFIX ALL PASSED", True, 60),
        ("cat /etc/passwd/", "Not a directory"),
        ("rmdir /", "Device or resource busy"),
        ("mount -t proc proc /", "Device or resource busy"),
        ("mkdir -p %s && mount -t proc proc %s && awk '$2 ~ /fsfixmnt/ { print \"len=\" length($2) }' "
         "/proc/mounts; umount %s" % (longdir, longdir, longdir), "len=106"),
        ("echo '#!/bin/awk -f' > /tmp/fa; echo 'BEGIN { print \"awk\", \"saw\", ARGV[1] }' >> /tmp/fa", None),
        ("chmod 755 /tmp/fa && /tmp/fa hi", "awk saw hi"),
        ("echo '#!/bin/sh' > /tmp/fs; echo 'echo sh got $0 $1' >> /tmp/fs; chmod 755 /tmp/fs", None),
        ("echo x | xargs /tmp/fs", "sh got /tmp/fs x"),
        # the kernel refuses a text file without #! (ENOEXEC); execvp, used by
        # xargs, then runs it with /bin/sh, as glibc's does
        ("echo just text > /tmp/fj; chmod 755 /tmp/fj; echo x | xargs /tmp/fj", "command not found: just"),
        ("cp /tmp/fsfix /tmp/fsfix-su && chmod 4755 /tmp/fsfix-su && echo s > /tmp/fsfix-secret && "
         "chmod 600 /tmp/fsfix-secret && mkdir /tmp/fsfix-nox && chmod 644 /tmp/fsfix-nox", None),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("/tmp/fsfix-su access", "FSFIX ACCESS PASSED"),
        ("cd /tmp/fsfix-nox", "cd: permission denied"),
        ("exit", None),
    ], extra=["-fsdev", "local,id=fsfix,path=%s,security_model=none" % fsfix_share,
              "-device", "virtio-9p-device,fsdev=fsfix,mount_tag=host"])

    # Kernel signal, process and network rules seen from the shell: an
    # ordinary user may not signal root's processes, stop the machine
    # (dbg break, dbg fscrash) or run the profiler; an owner may chgrp a file
    # to their own group, not to another; a new profiling rate takes effect.
    interactive("kernel signal and net fixes", [
        ("sleep 1000 &", None),
        ("profile start 1000; profile start 2000; head -1 /proc/profile; profile stop; profile clear",
         "running, 2000 Hz"),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("kill $(pgrep sleep)", "Operation not permitted"),
        ("profile start", "Operation not permitted"),
        ("dbg fscrash after-log", "Operation not permitted"),
        ("dbg break; echo machine' 'still' 'up", "machine still up"),
        ("echo x > /tmp/gf; chgrp guest /tmp/gf && echo chgrp' 'done", "chgrp done"),
        ("chgrp root /tmp/gf", "Operation not permitted"),
        ("exit", None),
        ("kill $(pgrep sleep); sleep 0.2; pgrep -c sleep", "0"),
    ])

    # Fault injection: workloads whose kernel calls fail at random (kmalloc,
    # page allocations, disk I/O, then all three) must not crash or hang the
    # kernel, the counts must show failures, and afterwards the system must
    # work. Only the marked workload fails: the shell driving the test never
    # does. On a disk of its own: injected write errors may damage the
    # filesystem on purpose. A write error makes the root filesystem
    # read-only (fs.errors=remount-ro): each round with disk errors ends
    # with mount -o remount,rw /, and a run with every disk write failing
    # checks the read-only state itself.
    faultimg = scratch("test-fault.img")
    work = ("i=0; while [ $i -lt 30 ]; do echo data$i > /tmp/ft$i; cat /tmp/ft$i /etc/passwd > /dev/null;"
            " ls -l /bin > /dev/null; i=$((i+1)); done; rm -f /tmp/ft*")
    def rounds(opts, name):
        """Six runs of the workload under fault with these options (a run
        whose shell cannot even start ends at once: the others get going)."""
        return ("for r in 1 2 3 4 5 6; do fault %s sh -c '%s'; done > /dev/null 2>&1; "
                "echo %s' 'rounds' 'done" % (opts, work, name))

    interactive("fault injection", [
        ("fault -k 1 true; fault | grep '^kmalloc'", " 1%"),
        (rounds("-k 3", "kmalloc"), "kmalloc rounds done", True, 300),
        (rounds("-k 0 -p 5", "page"), "page rounds done", True, 300),
        (rounds("-p 0 -b 10", "disk") + "; mount -o remount,rw / 2> /dev/null",
         "disk rounds done", True, 300),
        (rounds("-k 2 -p 2 -b 5", "mixed") + "; mount -o remount,rw / 2> /dev/null",
         "mixed rounds done", True, 300),
        ("fault | awk '$1 != \"point\" && $1 != \"scope:\" && $1 != \"injected\" && $4 > 0 {n++} END {print n \" points failed\"}'",
         "3 points failed"),
        ("fault off; fault | grep -c ' 0%'", "4"),
        ("echo after > /tmp/after; tr a-z A-Z < /tmp/after; rm /tmp/after", "AFTER"),
        # read-only: by remount, then after a commit that cannot be written
        ("mount -o remount,ro /; mount | grep ' on / '", "(ro)"),
        ("touch /tmp/z", "Read-only file system"),
        ("mount -o remount,rw /; touch /tmp/z && rm /tmp/z && echo writable", "writable"),
        ("fault -w 100 sh -c 'echo x > /tmp/rotest'; fault -w 0; mount | grep ' on / '", "ro,errors"),
        ("mkdir /tmp/rodir", "Read-only file system"),
        ("cat /proc/mounts | grep -c ' / efs ro,errors'", "1"),
        ("mount -o remount,rw /; rm -f /tmp/rotest; mkdir /tmp/rodir && rmdir /tmp/rodir && echo rw' 'again",
         "rw again"),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("fault -k 1 true", "root only"),
        ("exit", None),
    ], image=faultimg)

    interactive("toolchain and editors", [
        ("echo '#include <stdio.h>' > /tmp/h.c", None),
        ("echo 'int main(void) { printf(\"tcc says %d\", 6 * 7); puts(\"\"); return 0; }' >> /tmp/h.c",
         None),
        ("tcc -o /tmp/h /tmp/h.c && /tmp/h", "tcc says 42"),
        ("tcc -run /tmp/h.c | cat", "tcc says 42"),
        ("cc -o /tmp/hc /tmp/h.c && /tmp/hc | tr a-z A-Z", "TCC SAYS 42"),
        ("cd /usr/src && make bin/cat && bin/cat /etc/passwd; cd /", "guest:x:1000"),
        ("vi /tmp/v.txt", None, False), (b"ihello from vi", None, False), (b"\x1b", None, False),
        (b"yyp:s/vi/ex/\r", None, False), (b":wq\r", None),
        ("cat /tmp/v.txt", "hello from vi\r\nhello from ex"),
        ("emacs /tmp/e.txt", None, False), (b"hello from emacs", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("cat /tmp/e.txt", "hello from emacs"),
        # Shift-Tab outdents one line, then each line of a region (a tab
        # goes whole); C-u 2 takes two steps
        ("printf '        a;\\n\\tb;\\n            c;\\n          d;\\n' > /tmp/o.c", None),
        ("emacs /tmp/o.c", None, False), (b"\x1b[Z", None, False),
        (b"\x0e\x00\x0e\x05\x1b[Z", None, False),
        (b"\x07\x0e\x15\x32\x1b[Z", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("tr ' \\t' '.T' < /tmp/o.c", "....a;\r\nb;\r\n........c;\r\n..d;"),
        # Tab with the region showing indents its lines (not blank ones, not
        # a last line the region only reaches the start of) and keeps the
        # region: Tab, C-u 2 Tab, Shift-Tab; then C-g and a plain Tab
        # indents just the line, like the one above
        ("printf 'a;\\n\\n  b;\\nc;\\n' > /tmp/i.c", None),
        ("emacs /tmp/i.c", None, False), (b"\x00\x0e\x0e\x0e\t", None, False),
        (b"\x15\x32\t", None, False), (b"\x1b[Z", None, False), (b"\x07\t", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("tr ' ' . < /tmp/i.c", "........a;\r\n\r\n..........b;\r\n..........c;"),
        # a lone ESC is a Meta prefix: ESC (sent alone, long before the
        # next key) then < is M-<, the start of the buffer
        ("printf 'one\\ntwo\\n' > /tmp/m.txt", None),
        ("emacs /tmp/m.txt", None, False), (b"\x1b", None, False), (b"<", None, False),
        (b"zero.", None, False), (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("tr '\\n' . < /tmp/m.txt", "zero.one.two."),
        # a stray ^O (VDISCARD) throws output away only until the next key:
        # cat's echo and output of the line typed after it both show
        ("cat", None, False), (b"\x0fback\r", "back\r\nback", False), (b"\x04", None),
        # C-o opens a line: the newline goes in after point, point stays put
        ("printf 'ab\\n' > /tmp/co.txt", None),
        ("emacs /tmp/co.txt", None, False), (b"\x06\x0fX", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("tr '\\n' . < /tmp/co.txt", "aX.b."),
        # the first key after C-z and fg is a key, not swallowed by the
        # redraw for the resume: C-o right away still opens the line
        ("emacs /tmp/co.txt", None, False), (b"\x1a", "suspended"),
        ("fg", None, False), (b"\x0fY", None, False),
        (b"\x18\x13", None, False), (b"\x18\x03", None),
        ("tr '\\n' . < /tmp/co.txt", "Y.aX.b."),
        # line numbers: on in a programming mode, off in Fundamental, and
        # M-x display-line-numbers-mode toggles them per buffer
        ("printf 'int x;\\n' > /tmp/n.c", None),
        ("emacs /tmp/n.c", "  1 int x;", False),
        (b"\x1bxdisplay-line-numbers-mode\r", "Display-Line-Numbers mode disabled", False),
        (b"\x18\x03", None),
        ("emacs /tmp/m.txt", "(Fundamental)", False),
        (b"\x1bxdisplay-line-numbers-mode\r", "  1 zero.one", False),
        (b"\x18\x03", None),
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
    # terminals: stty and the window size, SIGWINCH from the terminal's size
    # report (which the line discipline takes out of the input), timed raw
    # reads, tput on terminfo, and curses: a box, keys and KEY_RESIZE
    interactive("terminals", [
        ("stty rows 30 cols 101; stty size", "30 101"),
        ("stty -a | head -1", "rows 30; columns 101;"),
        ("old=$(stty -g); stty intr ^X -echoctl; stty | tr '\\n' ' '; stty \"$old\"", "intr = ^X;"),
        ("stty | grep -c intr; stty -a | grep -c 'intr = .C;'", "0\r\n1"),
        ("stty bogus", "invalid argument 'bogus'"),
        ("trap 'echo got$((40+2))' WINCH", None),
        (b"\x1b[8;33;102t", "got42", False),
        ("trap - WINCH; stty size", "33 102"),
        ("echo $(tput cols)x$(tput lines) $(tput colors)", "102x33 256"),
        ("tput cup 4 9 | od -c | head -1", "033   [   5   ;   1   0   H"),
        ("tput setaf 200 | od -An -c", "033   [   3   8   ;   5   ;   2   0   0   m"),
        ("TERM=vt100 tput longname; TERM=vt100 tput setaf 1; echo rc=$?", "dec vt100 (w/advanced video)\r\nrc=1"),
        ("tput -T nosuch cols; echo rc=$?", "unknown terminal \"nosuch\"\r\nrc=3"),
        ("clear | od -c | head -1", "033   [   H 033   [   2   J"),
        ("TERM=dumb top", "terminal type 'dumb' cannot address the cursor"),
        ("TERM=nosuch top", "unknown terminal type 'nosuch'"),
        ("resize; echo rc=$?", "the terminal did not report its size\r\nrc=1", True, 10),
        ("stty -icanon min 0 time 5; echo n=$(dd bs=1 count=1 2>/dev/null | wc -c | tr -d ' '); stty sane", "n=0"),
        ("stty -echo; echo still-$((1+1)); stty echo", "still-2"),
        ("echo '#include <curses.h>' > /tmp/cw.c; echo '#include <stdio.h>' >> /tmp/cw.c", None),
        ("echo 'int main(void) { initscr(); cbreak(); noecho(); keypad(stdscr, 1);' >> /tmp/cw.c", None),
        ("echo 'WINDOW *w = newwin(3, 12, 1, 1); keypad(w, 1); box(w, 0, 0); mvwaddstr(w, 1, 1, \"in a box\");' >> /tmp/cw.c",
         None),
        ("echo 'wrefresh(w); int a = wgetch(w), b = wgetch(w), l = LINES, c = COLS; endwin();' >> /tmp/cw.c",
         None),
        ("echo 'printf(\"keys %s,%s size %dx%d\\\\n\", keyname(a), keyname(b), c, l); return 0; }' >> /tmp/cw.c",
         None),
        ("tcc -o /tmp/cw /tmp/cw.c && /tmp/cw", "in a box", False),
        (b"\x1b[8;20;60t", None, False),
        (b"\x1bOA", "keys KEY_RESIZE,KEY_UP size 60x20"),
        ("stty size", "20 60"),
        # less and edit lay the screen out again when the window changes size
        # (the harness drops escape sequences before matching)
        ("seq 100 > /tmp/n; less /tmp/n", "19\r\n\r", False),
        (b"\x1b[8;12;50t", "10\r\n11\r\n\r", False),
        (b" ", "21\r\n22\r\n\r", False),     # the next page: 11 lines now, not 19
        (b"q", None),
        ("echo hi > /tmp/e; edit /tmp/e", "L1", False),
        (b"\x1b[8;10;40t", "-UUU:---  e                  All  L1    ", False),
        (b"\x18\x03", None),
        ("stty size", "10 40"),
    ])

    # Pseudo-terminals: tests/guest/ptytest.c (from a 9p share) checks
    # openpty, the slave's line discipline, the size, locking, EIO and the
    # hangup of forkpty's child; then a telnet login over the loopback
    # (telnetd, telnet with ^X as its escape since ^] is the monitor's): the
    # session is on /dev/ttyp0 (login gives it to the user) with the
    # console's size, ^C reaches its job,
    # a console resize reaches it, and quitting the client hangs it up,
    # background job included, and frees the pair.
    pty_share = os.path.join(build, "test-pty")
    shutil.rmtree(pty_share, ignore_errors=True)
    os.makedirs(pty_share)
    shutil.copy(os.path.join(ROOT, "tests", "guest", "ptytest.c"), pty_share)
    guest = "guest@eunuchs:~% "
    interactive("pseudo-terminals", [
        ("tcc -o /tmp/pt /mnt/host/ptytest.c && /tmp/pt", "PTY PASS", True, 60),
        ("ls -l /dev/ptmx | cut -c1-10", "crw-rw-rw-"),
        ("telnetd & sleep 1", "telnetd: telnet on port 23"),
        ("telnet -e ^X localhost", "Escape character is '^X'.", False),
        (None, "login: ", False),
        ("guest", guest, False),
        ("tty", "/dev/ttyp0", False), (None, guest, False),
        ("echo owner=$(ls -l /dev/ttyp0 | awk '{print $3}')", "owner=guest", False), (None, guest, False),
        ("stty size", "24 80", False), (None, guest, False),
        ("echo n=$(who | grep -c 'guest *ttyp0 .*(127.0.0.1)')", "n=1", False), (None, guest, False),
        ("sleep 30", None, False),
        (b"\x03", guest, False),
        (b"\x1b[8;33;102t", None, False),
        ("stty size", "33 102", False), (None, guest, False),
        ("sleep 300 &", guest, False),
        (b"\x18", "telnet> ", False),
        ("quit", "Connection closed."),
        ("sleep 1; echo n=$(ps -ef | grep -v grep | grep -c 'sleep 300') p=$(ls /dev | grep -c ttyp)", "n=0 p=0"),
        ("last guest | head -1 | grep -c 'ttyp0 *127.0.0.1'", "1\r\n"),
        ("stty sane; echo n=$(who | grep -c ttyp)", "n=0"),
    ], extra=["-fsdev", "local,id=pty,path=%s,security_model=none" % pty_share,
              "-device", "virtio-9p-device,fsdev=pty,mount_tag=host"])

    # Logins and accounts: passwords in /etc/shadow (SHA-256 crypt), login,
    # su and passwd (setuid root), useradd and userdel, supplementary groups,
    # who, last; init s (single-user) and back, with /etc/rc starting a
    # daemon. On a disk of its own: the accounts stay out of later stages.
    loginimg = os.path.join(build, "test-login.img")
    shutil.copyfile(img, loginimg)
    interactive("logins and modes", [
        ("ls -l /bin/login /bin/passwd /etc/shadow | cut -c1-10 | paste -s -d,",
         "-rwsr-xr-x,-rwsr-xr-x,-rw-------"),
        ("useradd -G guest alice && grep alice /etc/passwd /etc/group | paste -s -d' '",
         "/etc/passwd:alice:x:1001:1001::/home/alice:/bin/esh /etc/group:guest:x:1000:alice /etc/group:alice:x:1001:"),
        # The home is made by default (-M skips it), owned by the user.
        ("useradd -M bob && ls /home | paste -s -d, && userdel bob && ls -ld /home/alice | cut -c1-10",
         "alice,guest\r\ndrwxr-xr-x"),
        ("ls -ln /home | grep -c ' 1001 *1001 '", "1"),
        ("passwd -S alice", "alice L "),            # locked until it has a password
        ("passwd alice", "New password: ", False),
        ("s3cret", "Retype new password: ", False),
        ("s3cret", "passwd: password updated"),
        ("grep alice /etc/shadow | cut -c1-9", "alice:$5$"),
        ("exit", "login: ", False),
        ("alice", "Password: ", False),
        ("wrong", "Login incorrect", False),
        (None, "login: ", False),
        ("alice", "Password: ", False),
        ("s3cret", "alice@eunuchs:~% ", False),
        ("id", "uid=1001(alice) gid=1001(alice) groups=1001(alice),1000(guest)"),
        ("grep groups /proc/$$/status", "groups 1001 1000"),
        ("touch /tmp/g && chown alice:guest /tmp/g && ls -l /tmp/g | awk '{print $4}'", "guest"),
        ("cat /etc/shadow", "Permission denied"),
        ("who", "alice      console"),
        ("passwd", "Current password: ", False),
        ("nope", "Authentication failure"),
        ("su -c 'echo as-$(id -u)' guest", "as-1000"),   # guest has no password
        ("passwd root", "only root may change"),
        ("useradd bob", "only root may add"),
        ("init s", "only root may change the mode"),
        ("exit", "login: ", False),
        ("root", "Last login:", False), (None, "root@eunuchs:/# ", False),
        ("last alice | head -1", "alice      console"),
        ("passwd root", "New password: ", False),
        ("rootpw", "Retype new password: ", False),
        ("rootpw", "passwd: password updated"),
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("su -c whoami", "Password: ", False),
        ("rootpw", "root"),
        ("su -c whoami", "Password: ", False),
        ("bad", "su: Authentication failure"),
        ("exit", None),
        ("passwd -d root && passwd -S root", "root NP"),
        ("echo 'daemons=\"echod\"' >> /etc/rc.conf; init s", "init: single-user mode", False),
        (None, "root@eunuchs:/# ", False),
        ("echo users=$(who | wc -l | tr -d ' ')", "users=0"),
        ("exit", "rc: starting echod", False),
        (None, "login: ", False), ("root", "root@eunuchs:/# ", False),
        ("pgrep -x echod > /dev/null && echo up", "up"),
        ("userdel -r alice; grep -c alice /etc/passwd /etc/group /etc/shadow; ls /home",
         "/etc/passwd:0\r\n/etc/group:0\r\n/etc/shadow:0\r\nguest"),
    ], image=loginimg)

    # Booting single-user (`single` on the kernel command line): a root
    # shell, no login; exiting it goes multi-user.
    interactive("single-user boot", [
        ("cat /proc/cmdline", "single"),
        ("echo users=$(who | wc -l | tr -d ' ')", "users=0"),
        ("exit", "init: multi-user mode", False),
        (None, "login: ", False), ("root", "root@eunuchs:/# ", False),
        ("who | awk '{print $1, $2}'", "root console"),
    ], append="single", single=True)

    interactive("boot loader, reboot", [
        ("su guest", None, False), (None, "guest@eunuchs:~% ", False),
        ("reboot", "Operation not permitted"),
        ("kinstall --rollback", "must be root"),
        ("exit", None),
        ("kinstall", "/boot.old/kernel.elf"),
        ("kinstall /bin/hello", "not a Eunuchs kernel"),
        ("kinstall /boot.old/kernel.elf", "in /boot/kernel.elf already"),
        ("kinstall --rollback", "(was in /boot.old/kernel.elf)"),
        ("rm /boot/kernel.elf && reboot", "eboot: boot:/kernel.elf: not found", False),
        (None, "eboot: loaded boot.old:/kernel.elf", False),
        (None, "Eunuchs 0.1 (riscv64)", False),
        (None, "login: ", False), ("root", "root@eunuchs:/# ", False),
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
        ("shutdown -r +5 back soon", "scheduled reboot at", False),   # (wall and the prompt race)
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
        (None, "login: ", False, 20), ("root", "root@eunuchs:/# ", False),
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
        # fsync on the share: a Tfsync to the host
        ("echo synced > /mnt/host/s.txt && sync /mnt/host/s.txt && echo fsync' 'ok", "fsync ok"),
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
    if not skipped("host share, Mac side"):
        finish("host share, Mac side", t0, problems, None)

    # Networking through QEMU's user-mode network: ping, HTTP from the Mac,
    # UDP, 1 MiB each way with CRC checks; then with 5% packet loss (over
    # loopback, so our TCP is at both ends; and a short transfer from the Mac).
    network("network", "", net_basics)
    network("network, 5% loss", "net.drop=5", net_lossy)

    # SSH: the kernel's random device (virtio-rng), then sshd against the
    # Mac's own OpenSSH (public key and password logins, exit codes, stdin,
    # stderr, bulk data both ways, a pty session), key files and fingerprints
    # that agree between the two ssh-keygens, and our client over loopback
    # (known_hosts, an interactive session with a resize and ~.). On a disk
    # of its own: keys and passwords stay out of later stages.
    if shutil.which("ssh") and shutil.which("ssh-keygen"):
        sshimg = os.path.join(build, "test-ssh.img")
        shutil.copyfile(img, sshimg)
        network("ssh", "", ssh_interop, image=sshimg)
    elif not skipped("ssh"):
        print("  %-22s skipped (no ssh on this Mac)" % "ssh", flush=True)

    if a.list:
        return 0
    if not started[0]:
        print("no stage is called %r (see --list)" % a.start)
        return 2
    if only and not results:
        print("no stage matches %r (see --list)" % a.only)
        return 2

    trace = os.path.join(build, "ktest-trace.bin")
    if os.path.exists(trace):
        subprocess.run([sys.executable, os.path.join(ROOT, "tools/trace/eutrace.py"), "perfetto",
                        trace, os.path.join(build, "ktest-trace.json")])

    write_results(build, results)
    failed = [r[0] for r in results if not r[1]]
    print("%d stages, %d passed, %d failed%s" % (len(results), len(results) - len(failed),
                                                 len(failed), ": " + ", ".join(failed) if failed else ""))
    return 1 if failed else 0


def write_results(build, results):
    """build/test-results.json, and the same as JUnit XML for CI tools."""
    from xml.sax.saxutils import escape, quoteattr
    rows = [{"name": n, "ok": ok, "seconds": round(secs, 1), "problem": prob,
             "log": os.path.relpath(log, ROOT) if log else None}
            for n, ok, secs, prob, log in results]
    with open(os.path.join(build, "test-results.json"), "w") as f:
        json.dump({"stages": rows, "passed": sum(r["ok"] for r in rows),
                   "failed": sum(not r["ok"] for r in rows)}, f, indent=1)
        f.write("\n")
    with open(os.path.join(build, "test-results.xml"), "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n')
        f.write('<testsuite name="eunuchs" tests="%d" failures="%d" time="%.1f">\n' %
                (len(rows), sum(not r["ok"] for r in rows), sum(r["seconds"] for r in rows)))
        for r in rows:
            f.write('  <testcase classname="make test" name=%s time="%.1f"' %
                    (quoteattr(r["name"]), r["seconds"]))
            if r["ok"]:
                f.write("/>\n")
                continue
            f.write(">\n    <failure message=%s>%s</failure>\n  </testcase>\n" %
                    (quoteattr(r["problem"]), escape("log: %s" % r["log"])))
        f.write("</testsuite>\n")


if __name__ == "__main__":
    sys.exit(main())
