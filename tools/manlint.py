#!/usr/bin/env python3
"""Check the manual pages in man/ (see man/README.md).

    tools/manlint.py [--no-coverage] [--no-mandoc] [--no-width] [PAGE...]

For each page: a .TH whose name and section match the file, a one-line NAME
section ("names \\- description"), SYNOPSIS and DESCRIPTION where expected,
only the macros user/bin/man.c understands, aliases (.so) that resolve, and
references (.BR name (N)) to pages that exist. With mandoc on the PATH, its
warnings and errors count too. Unless --no-width, each page is formatted by
user/bin/man.c (built for the host) at 78 columns, what man uses on an
80-column terminal, and any line it has to fold is reported. Unless
--no-coverage, every program in the image's /bin (from the Makefile) must
have a page in section 1 or 8.
Exit status 1 if anything is wrong.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAN = os.path.join(ROOT, "man")

MACROS = set("""TH SH SS PP LP P TP TQ IP HP RS RE B I SM SB BR RB IR RI BI IB nf fi EX EE br sp in ft
SY OP YS UR UE MT ME ad na hy nh ne PD DT ns""".split())

# names that are not programs or need no page of their own
NOT_PROGRAMS = {"["}

errors = []


def known_specials():
    """The \\(xx names user/bin/man.c can show (its specials[] table)."""
    src = open(os.path.join(ROOT, "user", "bin", "man.c")).read()
    table = src[src.index("specials[] = {"):src.index("{ 0, 0 } };")]
    return set(re.findall(r'\{ "([^"]+)", "', table))


SPECIALS = known_specials()


def err(path, msg):
    errors.append("%s: %s" % (os.path.relpath(path, ROOT), msg))


def all_pages():
    pages = []
    for d in sorted(os.listdir(MAN)):
        m = re.fullmatch(r"man([1-9])", d)
        if not m:
            continue
        for f in sorted(os.listdir(os.path.join(MAN, d))):
            pages.append(os.path.join(MAN, d, f))
    return pages


def page_exists(name, sec):
    return os.path.exists(os.path.join(MAN, "man" + sec[0], "%s.%s" % (name, sec)))


def check(path):
    d = os.path.basename(os.path.dirname(path))
    sec = d[3:]
    base = os.path.basename(path)
    m = re.fullmatch(r"(.+)\.([1-9][a-z]*)", base)
    if not m or m.group(2)[0] != sec:
        err(path, "file name is not NAME.%s" % sec)
        return
    name = m.group(1)
    text = open(path, encoding="utf-8").read()
    stripped = text.strip()
    if stripped.startswith(".so "):
        lines = stripped.splitlines()
        if len(lines) != 1:
            err(path, ".so page has more than one line")
        target = lines[0][4:].strip()
        if not os.path.exists(os.path.join(MAN, target)):
            err(path, ".so target %s does not exist" % target)
        return
    lines = text.splitlines()
    if not lines or not lines[0].startswith(".TH "):
        err(path, "first line is not .TH")
    else:
        th = re.findall(r'"[^"]*"|\S+', lines[0][4:])
        th = [t.strip('"') for t in th]
        if len(th) < 4:
            err(path, ".TH needs NAME SECTION DATE SOURCE")
        else:
            if th[0] != name.upper():
                err(path, ".TH name %s, expected %s" % (th[0], name.upper()))
            if th[1] != m.group(2):
                err(path, ".TH section %s, expected %s" % (th[1], m.group(2)))
            if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", th[2]):
                err(path, ".TH date should be YYYY-MM-DD")
    sections = []
    for i, l in enumerate(lines):
        if l.startswith(".SH"):
            sections.append(l[3:].strip().strip('"'))
        if l.startswith(".") and not l.startswith(".\\\"") and l.strip() != ".":
            mac = l[1:].split()[0] if l[1:].split() else ""
            if mac and mac not in MACROS and mac != "so":
                err(path, "line %d: macro .%s is not understood by man" % (i + 1, mac))
            if mac in ("B", "I", "BR", "RB", "IR", "RI", "BI", "IB"):
                nargs = len(re.findall(r'"[^"]*"|\S+', l[len(mac) + 1:]))
                if nargs > 20:
                    err(path, "line %d: .%s with %d arguments (man takes 20)" % (i + 1, mac, nargs))
        for ref in re.findall(r"^\.BR\s+(\S+)\s+\((\d[a-z]*)\)", l):
            pass
    if not sections or sections[0] != "NAME":
        err(path, "the first section is not NAME")
    else:
        i = lines.index(next(l for l in lines if l.startswith(".SH") and "NAME" in l))
        nl = lines[i + 1] if i + 1 < len(lines) else ""
        if " \\- " not in nl:
            err(path, "the NAME line needs 'names \\- description'")
        else:
            names = [n.strip() for n in nl.split(" \\- ")[0].split(",")]
            if name not in names:
                err(path, "the NAME line does not list %s" % name)
    for sp in re.findall(r"\\\((..)", text) + re.findall(r"\\\[([^\]]+)\]", text):
        if sp not in SPECIALS:
            err(path, "special character \\(%s is not known to man" % sp)
    want = ["DESCRIPTION"]
    if sec in "1238" and name != "intro":
        want.insert(0, "SYNOPSIS")
    for w in want:
        if w not in sections:
            err(path, "no %s section" % w)
    # references to other pages
    for nm, s in re.findall(r"^\.(?:BR|IR)\s+\"?([A-Za-z0-9_.+\[-]+)\"?\s+\((\d[a-z]*)\)", text, re.M):
        if not page_exists(nm, s):
            err(path, "refers to %s(%s), which has no page" % (nm, s))


WIDTH = 78                     # man's width on an 80-column terminal


def host_man(tmp):
    """user/bin/man.c built with the host's compiler, or None."""
    cc = os.environ.get("HOSTCC") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        return None
    exe = os.path.join(tmp, "man")
    r = subprocess.run([cc, "-O1", "-w", "-include", "sys/ioctl.h",
                        "-Deprintf(...)=fprintf(stderr, __VA_ARGS__)",
                        "-o", exe, os.path.join(ROOT, "user", "bin", "man.c")],
                       capture_output=True, text=True)
    if r.returncode:
        errors.append("cannot build user/bin/man.c for the host:\n" + r.stderr)
        return None
    return exe


def check_width(man, path):
    """Lines of PATH too wide for WIDTH columns (man reports each one it folds)."""
    env = dict(os.environ, MANWIDTH=str(WIDTH), MAN_WARN_WIDTH="1")
    r = subprocess.run([man, "-l", path], env=env, stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE, text=True)
    for line in r.stderr.splitlines():
        errors.append(line.replace(ROOT + "/", "") + " (fold or shorten it)")


def programs():
    """Every name in /bin, from the Makefile's lists and user/bin."""
    mk = open(os.path.join(ROOT, "Makefile")).read()
    names = set()
    for f in os.listdir(os.path.join(ROOT, "user", "bin")):
        if f.endswith(".c"):
            names.add(f[:-2])
        elif os.path.isdir(os.path.join(ROOT, "user", "bin", f)):
            names.add(f)
    for var in ("EUTILS_LINKS", "TEXTUTILS_LINKS", "FILEUTILS_LINKS", "SYSUTILS_LINKS", "TERMUTILS_LINKS", "LOGIN_LINKS", "SSH_LINKS"):
        m = re.search(r"^%s\s*=\s*((?:.*\\\n)*.*)$" % var, mk, re.M)
        if m:
            names.update(m.group(1).replace("\\\n", " ").split())
    for m in re.finditer(r"/bin/([\w\[.+-]+)=@/bin/", mk):
        names.add(m.group(1))
    names.add("tcc")
    for multi in ("eutils", "textutils", "fileutils", "sysutils", "termutils"):
        names.discard(multi)           # run only through their links
    return sorted(names - NOT_PROGRAMS)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    coverage = "--no-coverage" not in sys.argv
    use_mandoc = "--no-mandoc" not in sys.argv and shutil.which("mandoc")
    pages = [os.path.abspath(a) for a in args] if args else all_pages()
    tmp = tempfile.mkdtemp(prefix="manlint")
    man = host_man(tmp) if "--no-width" not in sys.argv else None
    for p in pages:
        check(p)
        alias = open(p).read().strip().startswith(".so ")
        if man and not alias:
            check_width(man, p)
        if use_mandoc and not alias:
            r = subprocess.run(["mandoc", "-T", "lint", "-W", "warning", p], capture_output=True, text=True)
            for line in (r.stdout + r.stderr).splitlines():
                if "cannot parse date" in line:
                    continue
                errors.append("mandoc: " + line.replace(ROOT + "/", ""))
    if coverage and not args:
        for prog in programs():
            if not (page_exists(prog, "1") or page_exists(prog, "8")):
                errors.append("no page for /bin/%s in section 1 or 8" % prog)
    shutil.rmtree(tmp, ignore_errors=True)
    for e in errors:
        print(e)
    n = len([p for p in pages])
    print("manlint: %d pages, %d problems" % (n, len(errors)))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
