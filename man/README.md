# The Eunuchs manual

`man/manN/NAME.N` is installed in the image as `/usr/share/man/manN/NAME.N`
(the Makefile's `MAN_PAGES`), where `man`, `apropos` and `whatis` find it
(`user/bin/man.c`). The pages are ordinary man(7) sources: they also render
with the Mac's `man -l` or `mandoc`, which is how they are checked.

## Sections

| Section | Contents |
|---|---|
| 1 | commands anyone can run |
| 2 | system calls |
| 3 | C library functions |
| 4 | devices (`/dev`) |
| 5 | file formats (configuration files, efs, `/proc`) |
| 7 | overviews and conventions |
| 8 | administration commands and daemons |

Every section has an `intro` page listing its contents.

## Writing a page

```
.TH NAME 1 2026-12-14 "Eunuchs 0.1"
.SH NAME
name, othername \- what it does, in lower case, no full stop
.SH SYNOPSIS
...
```

- **File and title.** `man/manN/name.N`; `.TH` with the name in capitals,
  the section, the date as YYYY-MM-DD, and `"Eunuchs 0.1"`.
- **The NAME line** is one line: the names the page covers, comma-separated,
  `\-`, and a short description. `apropos` and `whatis` read it.
- **Sections, in this order** (leave out what doesn't apply): NAME,
  SYNOPSIS, DESCRIPTION, OPTIONS, and for section 2 and 3 RETURN VALUE and
  ERRORS; then ENVIRONMENT, FILES, EXIT STATUS, EXAMPLES, NOTES, SEE ALSO,
  BUGS.
- **Fonts.** Command names, options and anything typed literally in bold
  (`.B`, `\fB`); arguments to replace, and file names, in italics (`.I`,
  `\fI`). References as `.BR ls (1)`. Use `.BR`/`.IR`/`.RB`/`.RI`/`.BI`/`.IB`
  to alternate fonts without spaces: `.RB [ \-a ]`, `.IR file ...`.
- **Escapes.** `\-` for every minus and option dash, `\e` for a backslash,
  `\(em` for a dash in prose, `\&` before a line-initial `.` or `'`.
- **Options** are a list of `.TP` paragraphs, one per option.
- **Examples** go between `.EX` and `.EE`.
- **Aliases.** A page for another name of the same thing is one line,
  `.so manN/other.N` (`man/man1/gunzip.1` is `.so man1/gzip.1`). `apropos`
  skips them.
- **What it says must be true of Eunuchs.** Read the program's source; list
  only the options it has; say where it differs from GNU, BSD or POSIX (in
  DESCRIPTION, NOTES or BUGS). Known limitations belong in BUGS.

## The macros `man` understands

`.TH .SH .SS .PP .LP .P .TP .TQ .IP .HP .RS .RE .B .I .SM .SB .BR .RB .IR .RI
.BI .IB .nf .fi .EX .EE .br .sp .in .ft .SY .OP .YS .UR .UE .MT .ME` and the
escapes `\fB \fI \fR \fP \- \e \\ \& \(xx \[xx] \c`, `\ ` and `\~`; other
requests are ignored. No mdoc (`.Dd .Nm ...`), tbl, eqn or macro definitions.

## Checking a page

```
mandoc -T lint man/man1/ls.1          # no ERROR or WARNING lines
cc -w -include sys/ioctl.h -D'eprintf(...)=fprintf(stderr,__VA_ARGS__)' \
   -o /tmp/man user/bin/man.c
MANWIDTH=78 /tmp/man -l man/man1/ls.1 # what an 80-column terminal shows
```

On a terminal `man` formats for the width less a small right margin (78
columns of 80), and folds any line still too wide, such as a long line in an
`.EX` example. Keep `.nf`/`.EX` lines within 78 columns as rendered (the body
is indented 7, more inside `.IP` or `.RS`); fold a long line of program
output by hand, indenting the rest by 4, and say so.

`tools/manlint.py` checks every page (title, NAME line, sections, macros,
aliases, cross-references, and lines too wide at 78 columns) and that every
program in `/bin` has a page; it runs in `make test-host`.
