#!/usr/bin/env python3
"""make gdb-check: smoke-test the GDB helpers (tools/gdb/eunuchs.py).

Boots a scratch copy of the disk image with QEMU's GDB stub on a free port,
waits for the login prompt, then runs GDB in batch mode: it attaches, loads
the helpers and runs every eu-* command once (with arguments where one is
needed). Fails if a command raises a Python error, if a command eu-help
lists is not exercised here (add it to COMMANDS), or if GDB cannot attach.
GDB's output goes to build/test-logs/gdb-check.log.
"""
import argparse
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from run_tests import Console  # noqa: E402

# Every eu-* command, with arguments that make it do real work.
COMMANDS = [
    "eu-help",
    "eu-dmesg 5",
    "eu-log",
    "eu-tf (struct trap_frame *)&cpus",        # (not a trap frame, but every field formats)
    "eu-platform",
    "eu-vm 0xffffffc080200000",
    "eu-meminfo",
    "eu-page 0x80200000",
    "eu-slab",
    "eu-ps",
    "eu-cpus",
    "eu-lockdep",
    'python gdb.execute("eu-bt %d" % int(gdb.parse_and_eval("initproc->thread->tid")))',
    "eu-trace 10",
    "eu-trace-dump",
    "eu-procs",
    "eu-bcache",
    "eu-files 1",
    "eu-profile-dump",
    "eu-mm 1",
    "eu-swap",
    "eu-pagecache",
    "eu-net",
]
ERRORS = ["Python Exception", "Error occurred in Python", "Traceback (most recent call last)",
          "Undefined command"]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", required=True, help="QEMU command without the disk")
    ap.add_argument("--image", required=True)
    ap.add_argument("--gdb", required=True)
    ap.add_argument("--kernel", required=True, help="the kernel ELF with symbols")
    a = ap.parse_args()
    if not shutil.which(a.gdb):
        print("gdb-check: %s not found (brew install riscv64-elf-gdb)" % a.gdb)
        return 1

    build = os.path.join(ROOT, "build")
    logs = os.path.join(build, "test-logs")
    os.makedirs(logs, exist_ok=True)
    img = os.path.join(build, "test-gdb.img")
    shutil.copyfile(a.image, img)
    port = free_port()
    qemu = shlex.split(a.qemu) + [
        "-global", "virtio-mmio.force-legacy=false",
        "-drive", "file=%s,if=none,format=raw,id=hd0" % img,
        "-device", "virtio-blk-device,drive=hd0",
        "-gdb", "tcp:127.0.0.1:%d" % port, "-append", "panic=shutdown"]

    problems = []
    with open(os.path.join(logs, "gdb-check-console.log"), "w") as clog:
        con = Console(qemu, clog)
        try:
            con.expect("login: ", 60)
            ex = ["set architecture riscv:rv64", "set confirm off", "set pagination off",
                  "target remote 127.0.0.1:%d" % port, "source %s" % os.path.join(ROOT, "tools/gdb/eunuchs.py")]
            for c in COMMANDS:
                ex += ["echo \\n=== %s\\n" % c.replace("\\", "\\\\"), c]
            ex.append("echo \\n=== end\\n")
            argv = [a.gdb, "-q", "-nx", "-batch"]
            for e in ex:
                argv += ["-ex", e]
            argv.append(a.kernel)
            t0 = time.time()
            r = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                               timeout=300, cwd=ROOT)   # (errors in place, after their command)
            out = r.stdout
        except Exception as e:
            out = ""
            problems.append("%s: %s" % (type(e).__name__, e))
        finally:
            con.close()
    with open(os.path.join(logs, "gdb-check.log"), "w") as f:
        f.write(out)

    if out:
        sections = dict(re.findall(r"^=== (.*)\n((?:(?!^=== ).*\n?)*)", out, re.M))
        if "end" not in sections:
            problems.append("GDB stopped before the last command")
        for c in COMMANDS:
            body = sections.get(c)
            if body is None:
                problems.append("%s: no output section" % c)
                continue
            bad = [e for e in ERRORS if e in body]
            if bad:
                problems.append("%s: %s" % (c, body.strip().splitlines()[-1] if body.strip() else bad[0]))
            elif not body.strip():
                problems.append("%s: no output" % c)
        listed = set(re.findall(r"^\s*(eu-[a-z-]+)", sections.get("eu-help", ""), re.M))
        tested = {c.split()[0] for c in COMMANDS} | {"eu-bt"}
        problems += ["%s: listed by eu-help but not exercised (add it to COMMANDS)" % c
                     for c in sorted(listed - tested)]
        if not listed:
            problems.append("eu-help listed no commands")

    if problems:
        print("gdb-check: FAILED (log in build/test-logs/gdb-check.log)")
        for p in problems:
            print("  " + p)
        return 1
    print("gdb-check: %d commands ok (%.1fs)" % (len(COMMANDS), time.time() - t0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
