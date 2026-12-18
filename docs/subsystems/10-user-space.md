# User space: libc, shell and commands

Everything that runs in U-mode: a small static C library (`user/lib/`), the headers programs compile against (`user/include/` plus the shared ABI in `lib/include/uapi/`), the shell (`esh`, also `/bin/sh`; it has [its own document](12-shell.md)), `init`, the multi-call binaries `eutils`, `textutils`, `fileutils` and `sysutils`, `sed`, `find`, `xargs`, `awk`, `bc`, `diff`, `tar`, `gzip`, a text editor (`edit`, also `vi` and `emacs`) and about twenty other programs. Every program is a static ELF linked at `0x10000` with the same startup code and the whole libc, and is copied into the efs disk image at build time. The libc is small and debugging-oriented, but covers most of what ordinary C programs expect: system call wrappers that set `errno`, buffered `FILE` stdio, `printf`/`scanf` with floating point, `strto*`, `qsort`, `getopt`, `math.h`, `time.h` with `strftime`, `setjmp`/`sigsetjmp`, POSIX regular expressions, `fnmatch`, `/etc/passwd` and `/etc/group` lookups, a first-fit `malloc` with magic numbers, a tail canary, checked poisoning and delayed reuse, and thin wrappers for signals, sockets and termios.

## Responsibilities and scope

What this subsystem does:

- **Program startup and exit.** `crt0.S` turns the initial stack built by the kernel's `do_exec` into `main(argc, argv)` with `environ` set; `exit` runs the `atexit` handlers, flushes every stdio stream and calls `SYS_exit`.
- **System call wrappers.** One generic `__syscall` stub (`syscall.S`) plus a C wrapper per call (`libc.c`, `net.c`) that converts `-errno` returns into `-1` and `errno`.
- **Library services.** Buffered stdio (`stdio.c`), formatted output (the kernel's `printf` core, shared through `lib/printf.c`, plus floating-point conversions compiled only for user space), `scanf`, string functions (`lib/string.c`, also shared, and `strings.c`), number conversion, sorting and searching, `getopt`, temporary files, heap allocation, environment handling, directory reading, `math.h`, time conversion and `strftime`, non-local jumps, regular expressions, `poll`/`select`, IPv4 address helpers, termios helpers and the Eunuchs-specific debug hooks (`dbg_*`).
- **The shell.** `esh`, a zsh-like shell with a line editor (`user/bin/esh/`), is described in [12-shell.md](12-shell.md). This document covers only how it fits in.
- **Commands.** `init` (pid 1), file and text tools, the pager, the editor, `make` (with `tcc`, see [13](13-toolchain.md)), process tools, network tools and servers, and test programs (`utests`, `stress`, `segv`, ...).
- **Disk-image contents.** Which files and links go into `build/fs.img` (`Makefile`: `UPROGS`, `EUTILS_LINKS`, `FS_FILES`).

What it does not do:

- No dynamic linking, no shared libraries, no threads (the kernel gives every process exactly one thread). Floating point works (`-march=rv64gc -mabi=lp64d`); the kernel switches FP registers lazily ([03](03-traps-interrupts-syscalls.md#lazy-floating-point-for-user-programs)).
- No locale (everything is the "C" locale, ASCII `ctype`), no wide characters, no time zones (local time is UTC), no `popen`, no constructors.
- No DNS (`resolve_host` knows numeric addresses and three fixed names).
- The kernel side of every mechanism used here (exec, signals, TTY line discipline, sockets, procfs) belongs to other subsystems. This document only describes the user-side contract; for example, the signal frame is built by `kernel/proc/signal.c` (`setup_frame`), and the initial stack by `kernel/proc/proc.c` (`do_exec`).

## Source map

| File | Role |
|---|---|
| `user/lib/crt0.S` | `_start`: sets `gp` and `fp`, computes `argc`/`argv`/`envp` from `sp`, calls `__libc_start`. |
| `user/lib/syscall.S` | `__syscall(nr, a0..a5)` (shuffles arguments into `a7`, `a0`-`a5`, `ecall`) and `__restore_rt` (signal return trampoline). |
| `user/lib/libc.c` | System call wrappers (process, file, credential, time, environment, terminal, signal), `strerror`/`strsignal`, `gmtime_r`, the `malloc` family, `getenv`/`setenv`/`unsetenv`/`putenv`, `execvp` (with the shell fallback), `exit`, `__libc_start`. |
| `user/lib/stdio.c` | `FILE` streams: `stdin`/`stdout`/`stderr`, `fopen` family, buffered reads and writes, `printf` family, `getline`, `tmpfile`, `perror`; `__stdio_flush_all`. |
| `user/lib/exit.c` | `exit` and `atexit` (32 handlers), alone in their object so that `tcc -run`'s `runmain.o` can supply its own ([13](13-toolchain.md#tcc--run)). |
| `user/lib/scanf.c` | `scanf`, `fscanf`, `sscanf` and their `v` forms. |
| `user/lib/stdlib.c` | `strto*` (integers and floating point), `ato*`, `abs`/`div` families, `qsort`, `bsearch`, `rand`, `abort`, `__assert_fail`, `system`, `realpath`, `mkstemp`/`mktemp`/`mkdtemp`, `getopt`, `reallocarray`. |
| `user/lib/strings.c` | The string functions not shared with the kernel: `strcpy`, `stpcpy`, `strncpy`, `strcat`, `strncat`, `strdup`, `strndup`, `strspn`, `strcspn`, `strpbrk`, `strtok`/`strtok_r`, `strsep`, `memchr`, `memrchr`, `strcasecmp`, `strncasecmp`, `strcoll`, `strxfrm`. |
| `user/lib/math.c` | `math.h`: argument reduction and series in 128-bit `long double` (software), rounded to `double`. |
| `user/lib/time.c` | `gmtime`, `localtime` (= UTC), `timegm`/`mktime`, `difftime`, `clock`, `asctime`/`ctime`, `strftime`, `tzset`. |
| `user/lib/setjmp.S`, `user/lib/sigsetjmp.c` | `setjmp`/`longjmp` (callee-saved integer and FP registers), `sigsetjmp`/`siglongjmp` (optionally the signal mask). |
| `user/lib/unistd2.c` | `ptrace` (glibc-style: `PTRACE_PEEK*` return the word read), `execl`, `execlp`, `execle` (the argument list becomes a vector), `utimensat`, `futimens`, `fsync`, `ftruncate`, `truncate`, `usleep`, `sysconf`, `gethostname` (truncates with `ENAMETOOLONG`), `ttyname` (finds the `/dev` character device with the descriptor's device number), `symlink`, `readlink`, `getloadavg` (reads `/proc/loadavg`). |
| `user/lib/mount.c` | `statfs`, `fstatfs`, `statvfs`, `fstatvfs`, `mount`, `umount`, `umount2`. |
| `user/lib/regex.c` | POSIX `regcomp`/`regexec`/`regerror`/`regfree`: BRE and ERE, compiled to a Pike VM (leftmost-longest), with backtracking only for back-references. |
| `user/lib/net.c` | Socket wrappers, `poll`, `select` (on top of `ppoll`), `inet_aton`/`inet_addr`/`inet_ntoa`, `resolve_host`. |
| `lib/printf.c` | `kvcbprintf` (callback-based formatter), `kvsnprintf`, `ksnprintf`. Shared with the kernel and host tests (`tests/host/test_printf.c`). The floating-point conversions and `%n` are inside `#ifdef FMT_FLOAT`, defined only for user code. |
| `lib/string.c` | `mem*`, `str*`, `strlcpy`, `memchr_inv`, `kstrtoul`. Shared with the kernel. |
| `lib/include/fmt.h`, `lib/include/kstring.h` | Prototypes for the two shared files; `kisspace`/`kisdigit`/`kisprint` inlines. |
| `lib/include/uapi/syscall.h` | `SYSCALLS` X-macro (number, name, argument count, strace format), `SYS_*` enum, `DBG_*` operations, `PROT_*`/`MAP_*`, `WNOHANG`. |
| `lib/include/uapi/errno.h` | `ERRNOS` X-macro (Linux numbers and messages). |
| `lib/include/uapi/signal.h` | `SIGNALS` X-macro (number, default action, description), `struct sigaction`, `SA_*`, `SIG_*`. |
| `lib/include/uapi/fs.h` | `O_*`, `F_*`, `S_*`, `struct stat`, `struct dirent`, `struct timespec`/`timeval`, `PATH_MAX`, `NAME_MAX`. |
| `lib/include/uapi/net.h` | Socket constants, `struct sockaddr_in`, `struct pollfd`, `POLL*`, `struct netif_req` and the `NET_IOC_*` ioctls. |
| `lib/include/uapi/termios.h` | `struct termios` (Linux layout), flags, `TCGETS`/`TIOC*` ioctl numbers, `struct winsize`. |
| `user/include/*.h` | POSIX-style headers: `unistd.h`, `stdio.h`, `stdlib.h`, `string.h`, `errno.h`, `fcntl.h`, `signal.h`, `dirent.h`, `termios.h`, `time.h`, `poll.h`, `netdb.h`, `eunuchs.h`, `stdint.h`, `inttypes.h`, `limits.h`, `ctype.h`, `assert.h`, `math.h`, `regex.h`, `fnmatch.h`, `pwd.h`, `grp.h`, `setjmp.h`, `sys/{mman,select,socket,stat,types,time,wait}.h`, `netinet/in.h`, `arpa/inet.h`. |
| `user/user.ld` | Linker script: text at `0x10000`, page-aligned r-x / r-- / rw- segments. |
| `user/bin/init.c` | pid 1: single- and multi-user modes (`/etc/rc`, a login on the console), shutting down, reaps orphans; `-1` mode for tests. |
| `user/bin/login.c` | The accounts programs, one setuid-root binary: `login`, `su`, `passwd`, `useradd`, `userdel`, `groupadd`, `groupdel`, `who`, `users`, `w`, `last` ([Logins and accounts](#logins-and-accounts)). |
| `user/lib/crypt.c`, `user/lib/users.c` | `crypt` (SHA-256, `$5$`); `shadow.h`, `initgroups`/`getgrouplist`, `getpass`, `utmp.h`. |
| `user/etc/shadow`, `user/etc/rc`, `user/etc/rc.conf`, `user/etc/rc.shutdown` | Password hashes (root and guest: none); multi-user startup and shutdown scripts and their settings. |
| `user/bin/esh/*.c` | The shell (one program from several files; see [12-shell.md](12-shell.md)). |
| `user/bin/eutils.c` | Multi-call binary: 34 small tools chosen by `argv[0]`. |
| `user/bin/textutils.c` | Multi-call binary: `sort uniq cut tr nl tac rev paste comm cmp fold expand od xxd strings cksum md5sum sha256sum` ([The text, file and system tools](#the-text-file-and-system-tools)). |
| `user/bin/fileutils.c` | Multi-call binary: `du df dd basename dirname realpath readlink mktemp chgrp file sync truncate mount umount seq expr test [ printf`. |
| `user/bin/sysutils.c` | Multi-call binary: `timeout nohup time whoami groups hostname tty printenv uptime cal pgrep pkill pidof killall watch`. |
| `user/bin/{sed,find,xargs}.c` | The stream editor, the file finder and the command-line builder. |
| `user/bin/{awk,bc,diff,tar,gzip}.c` | The awk language, the calculator, file comparison, ustar archives, and deflate compression (`gunzip` and `zcat` are links to `gzip`) ([The larger tools](#the-larger-tools-awk-bc-diff-tar-gzip)). |
| `user/lib/pwd.c`, `user/lib/fnmatch.c` | `getpwnam`/`getpwuid`/`getpwent` and `getgrnam`/`getgrgid`/`getgrent` over `/etc/passwd` and `/etc/group`; shell-pattern matching. |
| `user/bin/{ls,cat,grep,more,ps,top}.c` | Standalone file, text and process tools (`top` uses curses). |
| `user/bin/{free,vmstat,pmap,fincore,dropcache,swapon,memhog,fault}.c` | Memory and paging tools (and `fault`, fault injection) ([The memory tools](#the-memory-tools-top-vmstat-free-pmap-fincore-dropcache-swapon)). |
| `user/lib/curses.c`, `user/include/curses.h` | curses on terminfo, for full-screen programs ([curses](#curses-cursesh)). |
| `user/lib/term.c`, `user/include/term.h`, `user/etc/terminfo` | terminfo and termcap: `setupterm`, `tigetstr`, `tparm`, `tputs`, `tgetent`, `tgoto` ([terminfo](#terminfo-termh)). |
| `user/bin/termutils.c` | `stty`, `tput`, `clear`, `reset`, `resize` ([termutils](#terminal-commands-termutils)). |
| `user/bin/db/*.c` | `db`, the debugger ([14](14-debugger.md)). |
| `user/bin/edit/*.c` | The text editor, one program with a `vi` and an `emacs` personality (see [The editor](#the-editor-vi-and-emacs)). |
| `user/bin/{ping,nc,ifconfig,netstat}.c` | Network clients and configuration. |
| `user/bin/{httpd,telnetd,rshd,echod}.c`, `user/bin/telnet.c` | Network servers; the telnet client. |
| `user/bin/ssh/*.c` | `ssh`, `sshd` and `ssh-keygen`, one program ([SSH](#ssh-sshd-and-ssh-keygen)). |
| `user/lib/{sha2,chacha,c25519}.c`, `user/include/crypto.h` | SHA-256/512, ChaCha20, Poly1305, X25519 and Ed25519 (`crypto(3)`). |
| `user/bin/{utests,stress,segv,spin,exitcode,hello}.c` | Test and demonstration programs. |
| `user/etc/motd`, `user/etc/passwd`, `user/etc/group`, `user/etc/hostname`, `user/etc/eshrc` | Message of the day; user database (`root` 0, `guest` 1000, both with `/bin/esh`); group names (for `ps` and `ls`); host name for prompts; the shell's system-wide start-up file. |
| `user/www/index.html` | `httpd`'s default page (links into `/proc`). |
| `Makefile` (`UCFLAGS`, `ULIB`, `UPROGS`, `UMULTI`, `EUTILS_LINKS`, `TEXTUTILS_LINKS`, `FILEUTILS_LINKS`, `SYSUTILS_LINKS`, `FS_FILES`) | How user code is compiled, linked, stripped and put in the disk image. `UMULTI` links each directory `user/bin/NAME/` into one program `/bin/NAME`. |

## Concepts and data structures

### Address space of a user program

The linker script `user/user.ld` and the kernel's `do_exec` (`kernel/proc/proc.c`) together give this layout (constants from `kernel/include/proc.h`):

| Address | Contents | Set up by |
|---|---|---|
| `0x0` - `0x10000` | Unmapped (NULL guard). | kernel |
| `0x10000` | `.text` (r-x), starting with `.text.start` so `_start` is the first byte. | `user.ld` |
| next page | `.rodata` (r--), including `.srodata`. | `user.ld` |
| next page | `.data` + `.bss` (rw-). `__bss_start`/`__bss_end` mark the BSS. | `user.ld` |
| `PAGE_ALIGN(end of image)` | Heap, grown by `brk`. `do_brk` refuses to grow it to or past `USER_MMAP_BASE` or into another mapping. | kernel (`mm->brk_start`) |
| `0x2000000000` (`USER_MMAP_BASE`) | `mmap` area, anonymous and file mappings: each in the lowest free range, with guard pages, so freed ranges are reused. | kernel |
| `0x3ffff00000 - 8 MiB` .. `0x3ffff00000` (`USER_STACK_TOP`) | Stack, 8 MiB, demand-paged, with an unmapped gap below it. | kernel |

The linker discards `.comment`, `.riscv.attributes`, `.note*` and `.eh_frame*`. `__global_pointer$` is set to `__bss_start` with `PROVIDE`, and `_start` loads it into `gp` with relaxation disabled (the `.option norelax` block), so the linker can relax nearby small-data accesses to `gp`-relative ones.

### Initial stack (what `_start` sees)

`do_exec` copies the argument and environment strings to the top of the stack, then writes a vector below them and aligns `sp` down to 16 bytes:

```
USER_STACK_TOP  0x3ffff00000
                argv[0] string            (strings packed downwards, argv first,
                argv[1] string ...         then envp; no alignment between them)
                envp[0] string ...
                (padding to 16 bytes)
sp + 8*(argc+envc+4) .. : AT_NULL pair: 0, 0     <- the only auxv entry
                          NULL
                          envp[envc-1] ... envp[0]
sp + 8*(argc+2)         : envp[0]
sp + 8*(argc+1)         : NULL
sp + 8                  : argv[0] ... argv[argc-1]
sp                      : argc
```

The kernel also sets `a0 = argc`, `a1 = sp + 8` and `a2 = envp`, but `_start` does not rely on them: it reloads `argc` from `0(sp)` and computes `argv = sp + 8` and `envp = argv + argc + 1` itself. The auxiliary vector contains only `AT_NULL`; libc never reads it.

Limits come from `sys_execve`/`copy_strv`: at most `MAX_ARGS` = 2048 argument pointers and 2048 environment pointers, and `MAX_ARG_LEN` = 128 KiB of strings in total (both vectors together); more fails with `E2BIG`. The path is copied into a 128-byte buffer. An empty `argv` is replaced by the basename of the path.

### errno and the return convention

The kernel returns `-errno` in `a0` (Linux numbers from `uapi/errno.h`). `ret()` (a `static` copy in both `libc.c` and `net.c`) treats any value in `(-4096, 0)` as an error, stores the negated value in the global `int errno` and returns `-1`. A few wrappers skip `ret()` because the call cannot fail or because the raw value is the result: `getpid`, `getppid`, `getuid`, `geteuid`, `getgid`, `getegid`, `umask`, `uptime_ms`, `sync`, the `void` `dbg_*` calls, and the internal `brk` path. `mmap` maps an error to `MAP_FAILED`, `getcwd` to `NULL`.

`strerror` and `strsignal` are generated from the `ERRNOS` and `SIGNALS` X-macros, so they always match the kernel's numbering; `strerror(0)` is `"Success"`. `errno.h` adds the Linux aliases `EWOULDBLOCK` (= `EAGAIN`) and `ENOTSUP` (= `EOPNOTSUPP`); `EDOM` (33) is in the shared list for `math.h`.

### stdio streams

`stdio.c` implements `FILE` (an opaque type in `stdio.h`):

```
struct FILE {
    int fd, flags;          F_READ F_WRITE F_EOF F_ERR F_APPEND
    int mode;               _IOFBF, _IOLBF or _IONBF
    char *buf; size_t size;
    size_t pos, len;        reading: buf[pos..len) unread; writing: buf[0..pos) pending
    int writing;            the buffer holds output
    int ungot;              one ungetc character, or EOF
    int own_buf;
    struct FILE *next;      list of streams opened with fopen/fdopen/tmpfile
};
```

- **The three standard streams** are static: `stdin` (fd 0, fully buffered, `BUFSIZ` = 4096-byte static buffer), `stdout` (fd 1, **always line-buffered**, terminal or not, as Eunuchs programs have always expected; static buffer) and `stderr` (fd 2, unbuffered).
- **Other streams** (`fopen`, `fdopen`, `tmpfile`) are line-buffered if `isatty(fd)`, otherwise fully buffered. Their `BUFSIZ` buffer is allocated on first use; if that `malloc` fails the stream becomes unbuffered. `setvbuf`/`setbuf` change the mode or supply a buffer.
- **Writing.** Bytes are copied into the buffer, which is flushed when full and, for a line-buffered stream, when it contains a `'\n'`. `flush_out` loops until everything is written (retrying `EINTR`); a failed or zero-length `write` sets the error flag and drops the pending bytes. `put_count` reports how many of the caller's bytes were written or are still buffered, so `fwrite` returns the number of whole items that got out when an error stops it part way.
- **Reading.** `fill` reads up to a buffer's worth. Before reading stdin (or any stream on fd 0) it flushes stdout, so a prompt without a newline appears before input is awaited. `fread` of `BUFSIZ` bytes or more reads straight into the caller's memory. `ungetc` of the character just read backs up within the read buffer, so several characters can be pushed back that way (`scanf` relies on it after reading ahead); otherwise one extra character is held in `ungot`.
- **Switching direction and seeking.** `fseek` accounts for read-ahead and the pushed-back character; `fflush` of an input stream seeks the descriptor back over unread read-ahead and empties the buffer. On a pipe or terminal the `lseek` fails, and the read-ahead stays in the buffer to be read (it is not thrown away); output to such a stream then goes straight to the descriptor. As in ISO C, a `+` stream needs an `fseek` (or `fflush`) between reading and writing.
- **`remove`** tries `unlink`, and `rmdir` only if that failed with `EISDIR` (or `EPERM`), so a failure reports `unlink`'s error for anything that is not a directory.
- **Exit.** `exit` (`exit.c`) runs the `atexit` functions newest first, then calls `__stdio_flush_all` (`fflush(NULL)`: stdout, stderr and every stream on the open list) through a weak reference, so a program that uses no stdio does not pull it in, then `_exit`. stdio also registers `__stdio_flush_all` with `atexit` on its first output, for an `exit` that knows nothing about stdio (the one `tcc -run` links in). `_exit`, `_Exit` and a fatal signal flush nothing; `abort` flushes everything before raising `SIGABRT`.

The formatted-output functions all go through one formatter: `vfprintf` runs `kvcbprintf` into a 256-byte staging sink that is passed to the stream in chunks. `snprintf`/`vsnprintf` remain macros for the shared `ksnprintf`/`kvsnprintf`; `sprintf` is `kvsnprintf` with a 1 GiB limit; `asprintf` allocates. Eunuchs extras kept for older programs: `fflush_stdout()` is `fflush(stdout)`, and `fprintf_fd(fd, ...)` (and the `eprintf(...)` macro, `fprintf_fd(2, ...)`) flushes stdout first, then formats straight to the descriptor with `vdprintf` (no length limit), so error text never overtakes earlier standard output.

### malloc heap

```
struct block {               32 bytes, so user pointers stay 16-byte aligned
    unsigned long magic;     MAGIC_USED 0xa110c8ed or MAGIC_FREE 0xf4eeb10c
    size_t size;             usable bytes after the header (multiple of 16)
    size_t req;              bytes the caller asked for (the canary starts here)
    struct block *next;      free-list or quarantine link (only when free)
};
```

- Requests plus 8 canary bytes are rounded up to 16 bytes.
- There is one singly linked free list (`free_list`), kept in address order and searched first-fit from the lowest address.
- A free block is split if the remainder can hold a header plus 16 bytes (`sizeof(struct block) + 16` = 48). The remainder takes the block's place in the list.
- `free` (through `free_insert`) puts the block in its place in the list and merges it with the free block right after it and the free block right before it, when they are adjacent in memory. Long-running programs (the shell) therefore reuse freed memory for larger requests instead of fragmenting the heap.
- If nothing fits, the quarantine (below) is drained into the free list and the search repeated; only then does the heap grow by `sbrk(max(4096, n + 32))`. The surplus of the new chunk becomes a free block, merged with a free block that ends where the old heap ended.
- The heap is never returned to the kernel.
- `heap_used` and `heap_total` count bytes; `malloc_stats()` prints them.

Debugging checks (all in `libc.c`):

| Check | Where | Reports |
|---|---|---|
| Every block walked on the free list must have `MAGIC_FREE`. | `malloc` | `free list corrupted` |
| Freeing a block whose magic is already `MAGIC_FREE`. | `free` | `double free` (if the block was since merged into a neighbour, its header no longer has a magic and the report is the next row's) |
| Freeing a block whose magic is neither value. | `free` | `free of a pointer malloc did not return` (also catches an overwritten header) |
| `realloc` of a block without `MAGIC_USED`. | `realloc` | `realloc of a bad pointer` |
| Freed memory is filled with `0x6b` (the kernel's freed-page byte). | `free` | A use after free reads `0x6b6b...`, which is easy to spot in a fault report. |
| The bytes from `req` to the end of the block (at least 8) hold `0xfd`. | `free`, `realloc` | `OP: write past the end of a R-byte block (p): byte N after its end was overwritten` |
| The `0x6b` filling of a block (and of headers merged away) is intact when it is handed out. | `malloc` | `write after free at byte N of a freed S-byte block (p)` |

Freed blocks do not go back on the free list at once: they wait in a FIFO **quarantine** (`quarantine_release` frees the oldest when there are more than 64 blocks or 256 KiB), as in the kernel's slab debugging, so a use after free reads poison instead of a new object. `realloc` shrinks in place (resetting the canary) and otherwise allocates, copies `min(req, n)` bytes and frees. `MALLOC_CHECK_=0` in the environment turns off the canary, the poison check and the quarantine (`checking()` reads it once); the header checks stay.

`malloc_die` flushes stdout, prints `malloc: <what> (<ptr>) -- heap corruption or bad pointer` to stderr, emits a `dbg_mark("malloc abort")` trace event and kernel log line, and calls `_exit(134)` (the status a `SIGABRT` death would produce, but delivered as a normal exit).

### Environment

`environ` starts as the kernel-provided `envp` (pointers into the stack). `getenv` scans it linearly. The first `setenv` or `unsetenv` calls `own_environ`, which copies the pointers (at most 63) into the static `env_store[64]` and points `environ` there. `setenv` allocates `"NAME=value"` with `malloc` and replaces the entry in place (`env_put`); `putenv` puts the caller's string itself into the table, so changing the string changes the variable; `unsetenv` closes the gap by shifting later entries down. `setenv` and `unsetenv` reject a name that is empty or contains `=` (`EINVAL`). Strings removed or replaced are never freed. `execv` and `execvp` pass the current `environ` to `execve`. When `execvp`/`execlp` meet a file the kernel refuses with `ENOEXEC` (no ELF header, no `#!` line), they run it as `/bin/sh FILE ARGS...`, as glibc does.

The kernel's `proc_spawn` gives the first process `PATH=/bin`, `HOME=/`, `TERM=vt100`.

### DIR

`opendir` opens the path with `O_RDONLY | O_DIRECTORY` and mallocs a `struct DIR { int fd; int pos, n; struct dirent ents[16]; }`. `readdir` refills `ents` with one `getdents64` call when empty. `struct dirent` is a fixed 64-byte record (`d_ino`, `d_type`, `d_name[59]`), not Linux's variable-length one, so `readdir` simply indexes the array.

## How it works

### Building and linking

`UCFLAGS` (Makefile) compile user code with `-march=rv64gc -mabi=lp64d -mcmodel=medany -ffreestanding -fno-builtin -nostdlib -nostdinc -isystem <gcc include> -fno-pic -fno-stack-protector -fno-omit-frame-pointer -g -O1 -Wall -Wextra -Werror -std=gnu11 -Iuser/include -Ilib/include -DFMT_FLOAT`. Three points matter:

- `-fno-omit-frame-pointer` is required: the kernel's user backtraces (`proc_user_backtrace`) and the profiler walk frame records (`{prev fp, ra}` at `fp - 16`).
- `-fno-builtin` and `-fno-tree-loop-distribute-patterns` keep GCC from turning loops into calls to functions libc lacks.
- `-march=rv64gc -mabi=lp64d` is the hard-float ABI: `double` arguments travel in FP registers, and the compiler may use FP registers anywhere. `-DFMT_FLOAT` turns on the floating-point conversions in the shared `lib/printf.c`.

`ULIB` is the list of libc objects: `crt0.o` first, then one object for every `user/lib/*.c` and `user/lib/*.S` (a `wildcard`, so a new libc file needs no Makefile change), then `printf.o` and `string.o`. Everything but `crt0.o` is archived into `build/user/libc.a` (`ULIBA`), and programs link `crt0.o` plus `-Wl,--start-group libc.a -lgcc -Wl,--end-group` (`ULINK`, with `-nostdlib -static -T user/user.ld`), so each program takes only the libc members it uses: only curses programs carry curses, and programs shrank (`cat` from 498 KB to 266 KB). In-guest tcc builds already linked the sysroot's `libc.a`. `UPROGS` is `$(wildcard user/bin/*.c)`, so every C file in `user/bin` becomes a program. Each program is then copied with `objcopy --strip-debug` into `build/user/stripped/`; the stripped copy (symbol table kept for kernel backtraces) goes into the disk image, and the full one in `build/user/bin/` is for GDB and the profiler.

### Startup: `_start` to `main`

1. `_start` (`crt0.S`) loads `gp` from `__global_pointer$`, sets `fp = 0` (terminates the frame-pointer chain, which is what stops `proc_user_backtrace`), computes `argc`, `argv`, `envp` from `sp`, and calls `__libc_start`. If that ever returned, `_start` would spin in `1: j 1b`.
2. `__libc_start` (`libc.c`) sets `environ = envp` and calls `exit(main(argc, argv))`. `main` is declared with two arguments; programs use `environ` or `getenv` for the environment.
3. There is no BSS clearing in user space. The kernel's ELF loader (`elf_load`) copies the file bytes of each segment eagerly, and the rest of the segment (the BSS) stays zero.
4. `exit` runs the `atexit` functions (newest first), flushes stdio (`__stdio_flush_all`) and then calls `_exit`, which issues `SYS_exit` and loops forever in case it returns.

### A system call

`read(fd, buf, n)` expands to `ret(__syscall(SYS_read, fd, buf, n, 0, 0, 0))`. `__syscall` moves its first argument into `a7` and shifts the other six down into `a0`-`a5`, then executes `ecall`; the result comes back in `a0`. Because the stub follows the normal calling convention, any wrapper is a single C line. To add a wrapper: make sure the call is in the `SYSCALLS` X-macro in `uapi/syscall.h` (which also makes `strace` decode it), add the C function with `SCn(...)` and `ret()`, and declare it in the matching header.

### Signals

`sigaction` (`libc.c`) copies the caller's `struct sigaction` and always sets `sa_restorer = __restore_rt`, then calls `SYS_rt_sigaction`. The kernel's `setup_frame` refuses to deliver to a handler without a restorer and kills the process ("no restorer"), so a program must install handlers through these wrappers (or set `sa_restorer` itself).

Delivery, from the user's point of view:

1. On the way back to user mode, the kernel pushes a `struct sigframe` (magic `"SIGFRAME"`, all 32 registers, `sepc`, the mask to restore, the signal number, and the FP registers if the program has used floating point) below the interrupted `sp`, aligned to 16 bytes.
2. It sets `a0 = sig`, `ra = __restore_rt`, `sp` = the frame, `pc` = handler.
3. The handler returns into `__restore_rt` (`syscall.S`), which does `li a7, 139` (`SYS_rt_sigreturn`) and `ecall`. The kernel checks the magic, restores registers (FP ones included) and mask, and resumes the interrupted code. A handler may therefore use floating point freely.

The rest of the API:

- `signal(sig, h)` is `sigaction` with `sa_flags = 0` and an empty mask. Unlike glibc's `signal`, it does not set `SA_RESTART`, so slow calls interrupted by the handler fail with `EINTR`.
- `sigprocmask` and `sigsuspend` are direct wrappers. `sigset_t` is `uint32_t`, and `sigemptyset`/`sigaddset`/... are inline bit operations (`SIGBIT(s)` = `1u << s`).
- `pause` reads the current mask with `sigprocmask(SIG_BLOCK, NULL, &cur)` and calls `sigsuspend(&cur)`.
- `raise(sig)` is `kill(getpid(), sig)`.

The kernel honours `SA_RESTART`, `SA_NODEFER` and `SA_RESETHAND` (`signal_deliver`). The comment on `SA_RESTART` in `uapi/signal.h` ("interrupted calls still fail with EINTR") is out of date.

### Formatted output

`printf` → `vfprintf(stdout)` → `kvcbprintf(sink, ...)`. `kvcbprintf` (`lib/printf.c`) parses `%[flags][width][.prec][length]conv` with:

- flags `- + space # 0`;
- width and precision, including `*`;
- lengths `hh h l ll z t j`, and `L` (a `long double` argument, converted to `double` before formatting);
- conversions `d i u o x X p s c %`, and in user space (`FMT_FLOAT`) also `f F e E g G a A` and `n`.

`%p` always prints `0x`. `%s` of `NULL` prints `(null)`. An unknown conversion is printed literally (`%` and the character) so the mistake is visible. `kvsnprintf` always NUL-terminates when `size > 0` and returns the length the output would have had (C99 semantics), so callers that do `n += snprintf(...)` must clamp.

**Floating point** (`#ifdef FMT_FLOAT`; the kernel's copy has none, and neither does the host `test_printf` build):

- `sig_digits` estimates the decimal exponent from the binary one, scales the value by a power of ten in 128-bit `long double` (GCC's software implementation on RISC-V), and extracts up to 17 significant digits, which is enough to round-trip any `double` (`%.17g` of 0.1 is `0.10000000000000001`). The last digit is rounded half to even, where the half is exact in `long double`. Digits asked for beyond the 17th are zeros: `%f` of `1e300` does not print the exact binary value as glibc does, and `%.20f` of 0.1 ends in zeros.
- `%e` has at least two exponent digits; `%g` uses `%e` style when the exponent is below -4 or at least the precision (0 counts as 1), and drops trailing zeros unless `#` is given. The default precision is 6.
- `%a` prints the exact hexadecimal mantissa (`0x1p+0`, subnormals as `0x0.…p-1022`), trailing zero nibbles trimmed when there is no precision; a precision below 13 rounds half up.
- Infinities and NaNs print as `inf`/`nan` (`INF`/`NAN` for the upper-case conversions), with a sign from the sign bit or the `+`/space flags; the `0` flag does not apply to them.
- Output is limited to about 350 digits per conversion, so a huge precision is silently cut.

### Formatted input: `scanf`

`scanf.c` provides `scanf`, `fscanf`, `sscanf` and `vscanf`, `vfscanf`, `vsscanf`, over a small input abstraction (a string, or a `FILE` read with `fgetc`/`ungetc`):

- conversions `d i u o x X c s [...] f F e E g G a A p n %`, with widths and `*` (assignment suppression);
- lengths `hh` and `h`; `l`, `ll`, `j`, `z` and `t` all store a `long`; for floats no length means `float`, `l` `double`, `L` `long double`; `%n` honours `hh`, `h`, `l` and `ll` too (and `printf`'s `%n` all of `hh h l ll z j t`);
- `%[` with `^`, a leading `]`, and ranges; `%c` reads one character by default and adds no NUL;
- `%i` accepts `0x`, octal `0`, and also a `0b` binary prefix (an extension, from `strtoll` base 0);
- white space in the format skips any white space; other characters must match; `%%` matches a `%` after any white space, as C says.

Numbers are collected into a 512-byte buffer and converted with `strtoll`/`strtoull`/`strtold`. The return value is the number of assignments, or `EOF` if input ended before the first conversion.

### Numbers, sorting and other `stdlib.h` services

- **`strtol` family** (`strtol strtoul strtoll strtoull strtoimax strtoumax`, `atoi atol atoll`): base 0 detects `0x` and octal, and `0b` is also accepted; overflow returns the limit with `ERANGE`; `*end` is the start of the string when there were no digits; a base other than 0 or 2–36 returns 0 with `EINVAL`.
- **`strtod` family** (`strtod strtof strtold atof`): decimal and hexadecimal (`0x1.8p1`) forms, `inf`/`infinity` and `nan`/`nan(...)`. The value is built in `long double` from up to 19 significant digits, then rounded; `ERANGE` is set on overflow only.
- **`qsort`**: quicksort with median-of-three pivots, insertion sort for 12 elements or fewer, recursion on the smaller side (stack depth O(log n), worst case O(n²) time). `bsearch` is a binary search.
- **`rand`/`srand`, `random`/`srandom`**: one 64-bit linear congruential generator, `RAND_MAX` = 2³¹ − 1.
- **`getopt`** (declared in `unistd.h`, defined in `stdlib.c`): POSIX behaviour, stopping at the first non-option or `--`; a leading `:` in the option string selects quiet mode. No GNU argument permutation, no `::` optional arguments, no `getopt_long`. Setting `optind = 0` resets it.
- **`system`**: flushes all streams, runs `/bin/sh -c CMD` with `SIGINT`/`SIGQUIT` ignored in the caller while it waits, and returns the wait status.
- **`realpath`**: makes the path absolute with `getcwd` and walks it a component at a time: `.` and `..` are resolved, and each name is `lstat`ed, a symbolic link being replaced by its target (an absolute one restarting at `/`), at most 40 times (`ELOOP`). Every component must exist.
- **`mkstemp`, `mkdtemp`, `mktemp`**: replace a trailing `XXXXXX` with letters and digits, up to 100 tries with `O_EXCL`. `tmpfile` (stdio) creates and unlinks a file in `/tmp`; `tmpnam` makes `/tmp/tmp<pid>.<n>`.
- **`abort`** flushes all streams, restores the default `SIGABRT` action and raises it. `assert` (`assert.h`, honouring `NDEBUG`) prints `file:line: function: assertion failed: expr` and aborts.
- Also `abs labs llabs div ldiv lldiv reallocarray`.

### Mathematics: `math.h`

`math.c` computes in 128-bit `long double`, which is software arithmetic on RISC-V (libgcc's in GCC builds, tcc's `lib-arm64.c` in tcc builds), and rounds the result to `double`: arguments are reduced (by `ln 2` for exponentials, modulo π/2 for trigonometry) and Taylor or atanh series summed with enough guard bits to be correct to the last bit or two (`utests` checks agreement to 1e-14). `sqrt` uses the hardware `fsqrt.d` (through small inline-assembly helpers, `hw_sqrt`/`hw_sqrtf`). The libc uses no GCC floating-point builtins (`__builtin_inf`, `__builtin_nan`, `__builtin_sqrt`, ...), which tcc lacks; it uses `HUGE_VAL` and `NAN` instead, so GCC and tcc compile the same code (Eunuchs builds its own libc with tcc, [13](13-toolchain.md#eunuchs-builds-its-own-user-space-userbuildmk-make-selfhost)).

- Exponential and logarithmic: `exp exp2 expm1 log log2 log10 log1p pow` (`pow` multiplies exactly for integer exponents up to 64).
- Trigonometric and hyperbolic: `sin cos tan asin acos atan atan2 sinh cosh tanh`.
- Roots and distances: `sqrt cbrt hypot`.
- Rounding and remainders: `floor ceil trunc round lround rint lrint nearbyint modf fmod remainder` (`fmod` is exact).
- Manipulation and comparison: `fabs copysign frexp ldexp scalbn fmin fmax fdim fma` (`fma` is computed in `long double`, not fused).
- `float` versions of `fabs sqrt floor ceil sin cos pow exp log`; classification macros `fpclassify isnan isinf isfinite isnormal signbit`; `HUGE_VAL`, `INFINITY`, `NAN`, and the `M_PI`-style constants.

Because every step is a software `long double` operation, these functions are much slower than a hardware-`double` libm; fine for occasional use, poor for numeric inner loops.

Errors go to `errno` (`math_errhandling` is `MATH_ERRNO`; there are no exception flags): a domain error (`sqrt` or `log` of a negative number, `asin`/`acos` outside [-1, 1], `fmod`/`remainder` by 0 or of an infinity, `sin`/`cos`/`tan` of an infinity, a negative number to a non-integer power) sets `EDOM` and returns NaN; a pole error (`log(0)`, `pow(0, -1)`) and overflow or underflow to zero from finite arguments (`exp`, `exp2`, `expm1`, `pow`, `ldexp`, `hypot`, `sinh`, `cosh`, and the `float` `powf`/`expf` at `float` range) set `ERANGE`. NaN arguments propagate without an error.

### Time: `time.h`

Local time is UTC: `localtime`/`localtime_r` are `gmtime`/`gmtime_r`, `mktime` is `timegm`, `tzname` is `{"UTC", "UTC"}`, and `tzset` does nothing. `struct tm` has `tm_isdst` (always 0), `tm_gmtoff` (0) and `tm_zone` (`"UTC"`).

- `timegm`/`mktime` normalize out-of-range fields and fill in `tm_wday` and `tm_yday`.
- `strftime` supports `%a %A %b %h %B %c %C %d %D %e %F %G %g %H %I %j %k %l %m %M %n %p %P %r %R %s %S %t %T %u %V %w %U %W %x %X %y %Y %z %Z %%` (`%z` is `+0000`; `%G %g %V` are the ISO 8601 week-based year and week, from `iso_week`); `E` and `O` modifiers are accepted and ignored, and an unknown conversion is copied literally. It returns 0 if the result does not fit.
- `asctime`, `ctime` (and `_r` forms), `difftime`, and `clock` (the process's user and system CPU time in microseconds, from `getrusage`).
- `time`, `clock_gettime`, `gettimeofday` (also in `sys/time.h`), `nanosleep` and `sleep` are system call wrappers in `libc.c`. `sleep` is declared in `unistd.h`, as POSIX says, and also in `time.h`.

### Non-local jumps: `setjmp.h`

`setjmp` (`setjmp.S`) saves `ra`, `sp`, `s0`–`s11` and the callee-saved FP registers `fs0`–`fs11` in a 28-word `jmp_buf`; `longjmp` restores them and returns its value (1 if given 0). `_setjmp`/`_longjmp` are aliases. `sigsetjmp(env, savemask)` records `savemask` and, if it is non-zero, the current signal mask in two extra words of `sigjmp_buf`, then continues as `setjmp`; `siglongjmp` restores that mask before jumping. Plain `setjmp` does not save the mask.

### Regular expressions: `regex.h`

`regex.c` implements the POSIX interface (`regcomp`, `regexec`, `regerror`, `regfree`). `regcomp` parses the pattern into a small tree (alternation, concatenation, repetition, groups, character sets, anchors, back-references) and, unless it has a back-reference, compiles the tree into a program for a **Pike VM** (`I_CHAR`, `I_ANY`, `I_SET`, `I_ASSERT`, `I_SPLIT`, `I_JMP`, `I_SAVE`, `I_MATCH`; counted repetitions are expanded, and a program over `MAXINST` = 10,000 instructions is refused with `REG_ESPACE`). `vm_exec` runs every thread in lock step over the subject, one character at a time, deduplicating threads per instruction, so the time is O(subject × program) for any pattern. Patterns with back-references keep the old **backtracking** matcher with explicit continuations.

- **Syntax.** Basic (BRE, the default) and extended (`REG_EXTENDED`) syntax: `.`, `[...]` with ranges, negation and the classes `[:alpha:]`, `[:digit:]`, `[:alnum:]`, `[:upper:]`, `[:lower:]`, `[:space:]`, `[:blank:]`, `[:punct:]`, `[:print:]`, `[:graph:]`, `[:cntrl:]`, `[:xdigit:]` (no `[= =]` or `[. .]`); `*`; grouping with `\( \)` (BRE) or `( )` (ERE); intervals `\{m,n\}` or `{m,n}`; `+`, `?` and `|` in ERE, and as `\+`, `\?`, `\|` in BRE (the GNU extensions); back-references `\1`–`\9` in both; anchors `^` and `$` (in BRE only at the start and end of a branch). GNU escapes `\< \> \b \B \w \W \s \S \d \D`, plus `\n` and `\t`. An unmatched `\)` in a BRE is `REG_EPAREN`; an unmatched `)` in an ERE is an ordinary character, as POSIX says.
- **Flags.** `REG_ICASE`, `REG_NOSUB`, `REG_NEWLINE` (`.` and negated sets do not match a newline; `^`/`$` also match around one) for `regcomp`; `REG_NOTBOL`, `REG_NOTEOL` and the BSD `REG_STARTEND` (match only within `pmatch[0]`) for `regexec`.
- **Which match.** POSIX's leftmost-longest: the VM keeps, for each thread, the start of its match and its captures, prefers the earliest start, and among matches from that start keeps the longest (`a|ab` on `ab` matches `ab`); a thread's captures are compared left to right so earlier groups take as much as they can. Back-reference patterns are leftmost-first (the backtracker's first match).
- **Limits.** Only groups 1–9 are reported (`pmatch[10..]` are set to -1). The backtracker (back-references only) gives each start position at most 2,000,000 steps and fails to match there beyond that.
- **Errors.** The standard `REG_E*` codes, with messages from `regerror`.

`grep`, `sed`, `awk`, the pager's search and the editor's searches and substitutions use it; the shell's `[[ =~ ]]` does not (yet).

### Heap allocation

The flow is described under "malloc heap" above. `sbrk(inc)` caches the break in `cur_brk` (fetched with `brk(0)` the first time) and calls `brk(old + inc)`. `brk(addr)` stores whatever the kernel returns, which is the old break if the request was refused, and fails with `ENOMEM` if that differs from `addr`. `malloc` sets `ENOMEM` for a request over 1 TiB or when the heap cannot grow; `calloc` is `malloc` + `memset`, and returns `NULL` with `ENOMEM` if `n * size` overflows. `realloc(p, 0)` frees `p` and returns `NULL` (as glibc does). `realloc` returns the same pointer when the block is already big enough. Otherwise it allocates, copies and frees, and never grows in place.

Programs that want big, page-granular memory can use `mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)`. Files can be mapped too: `MAP_SHARED` (writes reach the file, at `msync`, `fsync` or later) or `MAP_PRIVATE` (writes make private copies), with `MAP_FIXED` or an address hint; shared anonymous memory is not supported (`EINVAL`). Touching a page wholly past the end of a mapped file is SIGBUS. The kernel rejects writable+executable mappings with `EACCES` (tested in `utests.c` `t_mmap`; file mappings in `t_mmap_file`, address reuse in `t_mmap_reuse`). Memory can exceed RAM: cold anonymous pages go to the swap partition ([02](02-memory.md)).

### poll and select

`poll(fds, n, ms)` converts milliseconds to a `timespec` and calls `ppoll`; a negative timeout passes `NULL` (wait forever). `select` builds a `struct pollfd` array on the stack (descriptors below `FD_SETSIZE` = 64; `nfds` is clamped to 64), polls, and rebuilds the sets: readable means `POLLIN|POLLHUP|POLLERR`, writable means `POLLOUT|POLLERR`, and exceptional means `POLLERR`. It returns the number of bits set, or fails with `EBADF` if `poll` reported `POLLNVAL` (a descriptor in a set is not open). It does not update `*timeout`.

### init

`init` (`user/bin/init.c`) runs as pid 1, started by the kernel's `kinit` (default `/bin/init`, overridable with the `init=` boot option; words after `--` on the command line are its arguments).

1. **Which way.** `init -1 PROG ARGS...` runs PROG once and returns its status (`128 + signal` if it was killed); the kernel then powers off with that result (the `utest` boot option starts `init -1 /bin/utests [arg]`). `init PROG ARGS...` runs PROG on the console and restarts it 200 ms after it exits (`init: PROG (pid N) exited with status S; restarting`), the old single-program behaviour: no rc, no utmp. Otherwise init has two modes.
2. **Boot.** It truncates `/var/run/utmp` and adds a `BOOT_TIME` record to it and to `/var/log/wtmp`. It starts single-user with `-s`, or when `/proc/cmdline` has `single` (or `-s`, `S`) before any `--`; otherwise multi-user.
3. **Single-user.** `init: single-user mode; exit the shell to go multi-user`, then `/bin/esh -l` as root (`HOME=/`) in a session of its own with the console as its controlling terminal (`setsid`, `TIOCSCTTY` with 1 to take it from init's own session, `tcsetpgrp`); login sessions start the same way. When it exits, init goes multi-user.
4. **Multi-user.** `init: multi-user mode`; `/bin/esh /etc/rc multiuser` in a session of its own without a terminal (stdin `/dev/null`, output to the console), waited for; then `/bin/login` in a login session (as above), again 200 ms after each session ends. When the login session's leader exits, the kernel hangs up its foreground job ([07](07-devices-and-tty.md#controlling-terminal-and-sessions)); init marks the login's utmp record `DEAD_PROCESS` (found by pid) and appends it to wtmp.
5. **Signals.** SIGTERM asks for single-user mode (`init s`), SIGUSR1 for a reboot, SIGUSR2 for power off (only root may signal pid 1; `shutdown`, `reboot`, `poweroff` and `halt` send them). init keeps them and SIGCHLD blocked except while it sleeps in `sigsuspend` (it reaps with `waitpid(WNOHANG)`), so a signal that arrives just before it sleeps still wakes it. Its children start with the default mask and handlers.
6. **Leaving multi-user** (`leave_multi`): `/etc/rc.shutdown` (if multi-user), then SIGHUP, SIGTERM and SIGCONT to every other process (`kill(-1)`; SIGHUP because the interactive shell ignores SIGTERM). It reaps for up to 5 s; if anything is left it prints `init: killing the processes that are left`, sends SIGKILL and reaps for up to 5 s more; every login still in utmp is logged out. For single-user mode it then starts the root shell. For a reboot or power off it first prints `init: rebooting` or `init: powering off`, and afterwards appends a `SHUTDOWN_TIME` record, calls `sync()` and `reboot(2)`.
7. **As a command** (not pid 1): `init s` (or `S`, `1`), `init 0`, `init 6` send SIGTERM, SIGUSR2 or SIGUSR1 to pid 1.

`/etc/rc` sets `PATH=/bin` and `shwordsplit`, reads `/etc/rc.conf`, makes `/var/run` and `/var/log`, and starts each name in `$daemons` in the background with `$NAME_flags`, appending its output to `/var/log/NAME.log`; then `/etc/rc.local` if present. `/etc/rc.shutdown` runs `pkill -x` on each daemon, then `/etc/rc.shutdown.local`. `rc.conf` ships with `daemons=""`.

### Logins and accounts

**Files.** `/etc/passwd` keeps `x` in the password field; the hashes are in `/etc/shadow` (mode 0600, the `:0600` in its `FS_FILES` spec), nine fields: `name:hash:lastchg:min:max:warn:inactive:expire:flag`. An empty hash means no password (root and guest ship that way), one starting with `!` or `*` is locked. `/etc/group`'s member lists are the supplementary groups.

**libc.** `crypt` (`user/lib/crypt.c`) is Drepper's SHA-256 crypt, as glibc and `openssl passwd -5`: `$5$[rounds=N$]salt$hash`, 5000 rounds by default, salts up to 16 characters; it returns NULL (`EINVAL`) for other methods. `crypt_gensalt_sha256` makes a 16-character salt from `/dev/urandom` if it exists, else a SHA-256 of both clocks, the pid and a stack address. `user/lib/users.c` has `getspnam`/`getspent`/`setspent`/`endspent`; `getgrouplist` and `initgroups` (the user's group plus every `/etc/group` line naming the user, at most 16, through `setgroups`); `getpass` (`/dev/tty` with `ECHO` off, else stdin and stderr; 127 characters); and `utmp.h`: `struct utmp` (type, pid, line, user, host, time), `getutent`/`setutent`/`endutent`, `pututline` (over the live record for the same line or pid, else the first dead one, else appended) and `updwtmp`.

**One binary.** `user/bin/login.c` is installed as `/bin/login`, mode 4755 (`:4755` in `FS_FILES`), with hard links `LOGIN_LINKS`: `su passwd useradd userdel groupadd groupdel who users w last`. `login`, `su` and `passwd` use root's rights; the four administration commands require a real uid of 0; `who`, `users`, `w` and `last` call `setgid(getgid())` and `setuid(getuid())` first. Account files are rewritten whole (`write_lines`: `FILE.new`, `fchmod`, `fsync`, `rename`).

- **`login [-p] [-h host] [-f user] [user]`**: makes the terminal sane (`ICANON ECHO ISIG ICRNL OPOST ONLCR`), prompts `HOST login: `, then `Password: ` through `getpass` unless the hash is empty; an unknown user is asked too. A failure sleeps 1 s and prints `Login incorrect`; three end it. Root only: `-f` (no password), `-h`. Then `/etc/nologin` (stops everyone but root), the previous login from wtmp, a `USER_PROCESS` record (line `console`, or `netPID` without a terminal) in utmp and wtmp, `initgroups`, `setgid`, `setuid`, `chdir` home (else `/`), an environment of `TERM` and `PATH` plus `HOME`, `SHELL`, `USER`, `LOGNAME` (`-p` keeps the rest), `Last login: ...` and `/etc/motd` unless `~/.hushlogin`, and `execl(shell, "-esh")`.
- **`su [-] [-l] [-c cmd] [-s shell] [user]`**: non-root callers give the target's password (none if it has an empty hash); `-s` is root's. It sets the groups and ids, `HOME`/`SHELL`/`USER`/`LOGNAME` (with `-`, a cleared environment first and a login shell), unsets `HISTFILE`, changes to the home directory and runs the shell (`-c`: `shell -c cmd`).
- **`passwd [user]`**: users change their own (after the current password, if they have one), root anyone's. The new one is asked twice and stored as `crypt(pw, crypt_gensalt_sha256())` with `lastchg` set to today; if `/etc/passwd` held a hash it is replaced by `x`. `-d` (empty), `-l` (prefix `!`), `-u` (remove it) are root's; `-S` prints `NAME P|NP|L YYYY-MM-DD`.
- **`useradd [-m|-M] [-u uid] [-g group] [-G g,...] [-d home] [-s shell] [-c comment] user`**: the first free uid from 1000, a group of its own with the user's name (the uid as gid if free), home `/home/NAME` (made, mode 755 and owned by the user, unless `-M`), shell `/bin/esh`, and a locked (`!`) shadow entry. **`userdel [-r] user`** removes the lines and memberships, and the user's own group if no one else uses it; `-r` removes the home directory tree. **`groupadd [-g gid] group`**, **`groupdel group`** (not a user's primary group).
- **`who [-H] [-q] [-b] [am i]`**, **`users`**, **`w`**, **`last [-n N] [user...]`** read utmp and wtmp; a utmp record whose pid no longer exists (`kill(pid, 0)` fails with `ESRCH`) is skipped. `w`'s WHAT is the command line of the newest process in the session (`sid` from `/proc/PID/status`). `last` pairs each login with the next record for its line, or a later boot (`crash`) or shutdown (`down`).

### The shell

The shell is `esh`; [12-shell.md](12-shell.md) describes the language, the line editor, and how they are implemented. As a user-space program, what matters here is:

- **One binary, several sources.** It is built from `user/bin/esh/*.c` by the `UMULTI` rule and installed as `/bin/esh`, with `/bin/sh` a hard link to it. Invoked as `sh`, it turns on `shwordsplit` for POSIX scripts.
- **Who runs it.** `login` execs it as `-esh` (a login shell), and init runs `esh -l` in single-user mode and `esh /etc/rc`; `su` execs the shell field of `/etc/passwd`.
- **The terminal.** It uses the TTY in raw mode while editing and restores the saved modes before running each command. It answers to the kernel's job control: process groups, `tcsetpgrp`, `SIGTTIN`/`SIGTTOU`, `WUNTRACED`. When the terminal answers a cursor-position query, it sets the kernel's window size with `TIOCSWINSZ`, so `top` and other programs see the real size.
- **libc.** It relies on the libc's buffered stdout (flushed before every `fork`), `malloc` (plus its own per-command arena), `opendir`/`readdir`, `poll`, and the termios and signal wrappers.

### The `more` and `less` pager

`more` (`user/bin/more.c`) is also installed as `/bin/less`, and the name it is run as picks the personality:

| | `more` | `less` |
|---|---|---|
| Start | Prints the first screen where the cursor is (no clearing). If everything fits on one screen, it just prints it and exits. | Clears the screen; marks rows past the end with `~`. |
| Prompt | `--More--(42%)`, or `--More--(Next file: x)` (`-d` adds a hint) | the file name on the first screen, then `:`; `(END)` at the end |
| End of the last file | exits | waits (`-E` exits, `-F` exits if it all fit) |
| Several files | `::::::::::::::` headers between them | `:n` / `:p` |

Both keep what they have read in memory, so they scroll backward as well as forward, even when reading a pipe. On `SIGWINCH` (and after a resume) the waiting `read` is interrupted, the size is measured again and the screen is redrawn from the same top line, like `r`.

**Keys.** `h` shows a summary. A number typed first is a count.
- Forward: Space/`f`/`^F`/PageDown a screen; Return/`j`/`^N`/Down a line; `d`/`^D` half a screen; `s` skips lines.
- Backward: `b`/`^B`/PageUp a screen; `k`/`y`/`^P`/Up a line; `u`/`^U` half a screen.
- Jumps: `g`/`<`/Home to line N (default 1); `G`/`>`/End to the end or line N; `p`/`%` to N percent.
- Search: `/pattern` forward, `?pattern` backward, `n`/`N` repeat it. Matches are shown in reverse video. Patterns are extended regular expressions (`regcomp` with `REG_EXTENDED`, and `REG_ICASE` under `-i`), matched with `REG_STARTEND` so a search can begin mid-line.
- Marks: `m` plus a letter sets one, `'` plus the letter returns to it.
- Files: `:n` and `:p` go to the next and previous file; `:f`, `=` or `^G` shows where you are.
- `!command` runs a shell command. `r`/`^L` redraws. `-N`, `-i` and `-R` toggle options. `q`, `Q`, `:q` or `ZZ` quits.

**Options.** `-N` line numbers; `-i` case-insensitive searches; `-R` passes color escapes (`ESC[...m`) through, so `ls --color=always | less -R` keeps its colors; `-s` squeezes runs of blank lines; `-F`, `-E` and `-d` as above; `-NUM` lines per screen; `+NUM` starts at a line and `+/PATTERN` at the first match. `-X`, `-c`, `-p`, `-f`, `-u`, `-l`, `-S` and `-K` are accepted and ignored.

**Terminal.**
- Keys are read from `/dev/tty`, so `ps aux | more` works, and the size comes from the terminal (`TIOCGWINSZ`, or `LINES`/`COLUMNS`).
- Long lines wrap, tabs expand to 8 columns, and control characters show as `^X`.
- Only `ICANON` and `ECHO` are turned off, so `^C` quits (status 130) and `^Z` suspends. Either way the terminal modes are restored, and after `fg` the screen is redrawn.
- When standard output is not a terminal, the pager just copies its input (with `::::` headers for several files in `more` style), so `cmd | more | wc -l` works.

**Not available:** following a growing file (`F`), an editor (`v`), and the alternate screen: after `less` quits, its last screen stays visible, as with `less -X`.

### The manual: man, apropos, whatis

The image has a manual in `/usr/share/man/manN/NAME.N`: a page for every command in `/bin` (sections 1 and 8), every system call (2), the C library (3), the devices in `/dev` (4), file formats such as `/etc/passwd`, efs and `/proc` (5), and overviews (7: `eunuchs`, `hier`, `signal`, `regex`, `bootparam`, `monitor`, `selfhost`, `path_resolution`, `man`, ...). Each section has an `intro` page listing it. The sources are in `man/manN/` of the tree (the Makefile's `MAN_PAGES` installs them); `man/README.md` is the style guide.

**`man`** (`user/bin/man.c`; `apropos` and `whatis` are links to it) finds `NAME.N` in each `MANPATH` directory (default `/usr/share/man`), trying the sections in the order 1 8 2 3 4 5 7 unless one is given (`man 2 read`), and follows a page that is only `.so manN/OTHER.N` (the aliases: `gunzip.1`, `fstat.2`, `fprintf.3`, ...). The formatter takes man(7) roff, the macros and escapes in `man(7)` (`.TH .SH .SS .PP .TP .TQ .IP .RS/.RE`, the font requests, `.nf/.fi`, `.EX/.EE`, `\f`, `\(xx`, ...): it fills and wraps text to the terminal's width (`TIOCGWINSZ`, at most 100 columns; `MANWIDTH` overrides), sets a `.TP` body beside its tag when the tag is short enough, and puts the `.TH` title and footer lines at the top and bottom. On a terminal, bold is `ESC[1m` and italics underlined `ESC[4m`, and the output goes through `$MANPAGER`, `$PAGER` or `less -R`; into a pipe it is plain text. `-a` shows every page of that name, `-w` prints paths, `-l` formats files. `apropos` (`man -k`) and `whatis` (`man -f`) read the NAME line (`names \- description`) of every page each time (there is no database): `apropos` matches an extended regex, case-blind, against names and descriptions; `whatis` an exact name.

The pages are standard man(7), so they also render with the Mac's `man -l` and `mandoc`. `tools/manlint.py` (in `make test-host`) checks each page's title, NAME line and sections, that it uses only the macros and special characters `man.c` knows, that aliases resolve and cross-references (`.BR name (N)`) point to pages that exist, that `mandoc -T lint` reports no warnings, and that every program in `/bin` has a page.

### The `ls` command

`ls` (`user/bin/ls.c`) behaves like GNU coreutils' `ls`, and BSD's where the letters agree. `ls --help` lists every option.

**Layout.**
- On a terminal it prints names in columns that fit the terminal width (`-C`; `-x` fills across). It uses GNU's layout: as many columns as fit, each as wide as its widest name plus two spaces. Otherwise it prints one name per line (`-1`).
- `-m` separates names with commas.
- `-l` gives the long format:
  - mode, link count, owner, group, size, modification time and name;
  - devices show `major, minor` instead of a size;
  - times older than six months, or in the future, show the year instead of the time;
  - a `total` line gives the blocks (1 KiB units) of the listed files.
- Long-format variants:
  - `-o` leaves out the group, `-g` the owner, and `-n` shows numeric ids;
  - `-h` gives human-readable sizes (1.5K, 23M);
  - `--full-time` and `--time-style=full-iso|long-iso|iso` choose the time format.
- `-i` and `-s` add inode numbers and block counts in any format.

**What is listed.**
- Arguments that are files come first, then the contents of each directory argument. Directories get a `dir:` header when there is more than one argument, or with `-R`.
- `-a` includes names starting with `.`, and `-A` does the same without `.` and `..`.
- `-d` lists directories themselves, and `-R` recurses.
- `-B` hides backup files (`~`), and `-I PAT`/`--hide=PAT` hides names matching a glob; as in GNU, `-a` and `-A` show `--hide`'s names again (not `-I`'s).

**Order.**
- By name (byte order), the default.
- `-t` newest first, or by ctime with `-c`.
- `-S` largest first, `-X` by extension, `-v` natural order (`b9` before `b10`), `-U` directory order.
- `-r` reverses any order, and `--group-directories-first` puts directories first.

**Names.**
- `-F` appends `/` to directories, `*` to executables, `|` to FIFOs, `=` to sockets and `@` to symbolic links; `-p` appends only the `/`.
- Symbolic links: entries are `lstat`ed, so a link shows as one (`l` in `-l`'s mode, `name -> target`, the `ln` color); `-L` follows every link, `-H` those named on the command line. A link named on the command line to a directory is listed as the directory unless `-l` or `-d` asks about the link. `-R` does not descend through links.
- `--color[=always|auto|never]` (and `-G`) colors names from `LS_COLORS`, using GNU's defaults for the keys it doesn't set:
  - `di` directories (bold blue), `ex` executables (bold green), `cd` and `bd` character and block devices, `pi` FIFOs, `so` sockets;
  - `ow` world-writable directories (blue on green), `tw` those with the sticky bit too (black on green, like `/tmp`), `st` other sticky directories (no default), `su`/`sg` setuid and setgid files;
  - `*.ext` rules.

  `/etc/eshrc` aliases `ls` to `ls --color=auto`.
- On a terminal, names that need quoting are shown the way the shell would quote them (`'a file'`). That's GNU's `shell-escape` style; `-N` prints names literally. `-Q` uses C-style double quotes, `-b` backslash escapes, and `-q` shows `?` for unprintable characters.

**Exit status:** 0 if everything worked; 1 for a minor problem, such as an unreadable subdirectory; 2 when a command-line argument couldn't be accessed (`ls: cannot access 'x': No such file or directory`).

**Not available:** access times (`-u` uses the modification time), and time zones (times are UTC).

### The `ps` command

`ps` (`user/bin/ps.c`) follows Linux's procps. An option with a dash is a System V option, one without is a BSD option, and a single command line can mix them, so both habits work: `ps -ef`, `ps -lf`, `ps -ejH`, `ps aux`, `ps axjf`.

**Selection.** With no options, `ps` lists processes that have your effective uid and your terminal (in BSD style, any of yours with a terminal).

| Options | Selects |
|---|---|
| `-e`, `-A`, `ax` | Every process. |
| `a` / `x` | BSD: lift "only mine" / lift "only with a terminal". |
| `-a` | Processes with a terminal, except session leaders. |
| `-d` | Everything except session leaders. |
| `-N`, `--deselect` | The opposite of the rest of the selection. |
| `-p`, `p`, `--pid`, `NNN` | By pid. |
| `--ppid` | By parent. |
| `-s`, `--sid` | By session. |
| `-g` | By session (a number) or group (a name). |
| `-u`, `U`, `--user` / `-U` | By effective / real user (names or numbers). |
| `-G`, `--group` | By real group. |
| `-t`, `t`, `--tty`, `T` | By terminal (`console`, or `-` for none); `T` means my terminal. |
| `-C` | By command name. |
| `r` | Narrows any selection to running processes. |

Lists are comma-separated. A process that matches any of the lists given is selected. `ps` exits with status 1 if it selects nothing, so `ps -p $pid >/dev/null` tests whether a process exists.

**Formats.**

| Options | Columns |
|---|---|
| (default) | `PID TTY TIME CMD`; BSD style: `PID TTY STAT TIME COMMAND` |
| `-f` | `UID PID PPID C STIME TTY TIME CMD` (with arguments) |
| `-F` | `-f` plus `SZ RSS PSR` |
| `-l`, `-lf` | `F S UID PID PPID C PRI NI ADDR SZ WCHAN TTY TIME CMD` (and `STIME` with `-f`) |
| `-j`, `-jf` | `PID PGID SID TTY TIME CMD`; with `-f`, `-f` plus `PGID SID` |
| `-L` | Adds `LWP` (and `NLWP` with `-f`); every process has one thread. |
| `u` | `USER PID %CPU %MEM VSZ RSS TTY STAT START TIME COMMAND` |
| `j` | `PPID PID PGID SID TTY TPGID STAT UID TIME COMMAND` |
| `l` | `F UID PID PPID PRI NI VSZ RSS WCHAN STAT TTY TIME COMMAND` |
| `v` | `PID TTY STAT TIME MAJFLT MINFLT SWAP VSZ RSS %MEM COMMAND` (`pid,tname,stat,bsdtime,majflt,minflt,swap,vsz,rss,%mem,args`) |
| `s` | `UID PID PENDING BLOCKED IGNORED CAUGHT STAT TTY TIME COMMAND` |
| `-o`, `o`, `--format LIST` | Your own columns: `ps -o pid,ppid,stat,wchan,args`. `name=HEADER` renames a column (the header runs to the end of the list unless a known column name follows a comma), and `name=` alone hides it. If every header is empty, no header line is printed. |
| `-O`, `O LIST` | `PID`, then `LIST`, then the rest of the default. |

**Other options.**
- `-H` indents commands by depth. `f`/`--forest` draws the tree with `\_` (`ps axjf`, `ps -ef --forest`).
- `--sort` and `k` sort by `[+|-]KEY,...` (`ps aux --sort=-rss`). The default order is by pid.
- `h`/`--no-headers` drops the header line.
- `c` shows the command name instead of the arguments; `n` shows numeric user and group ids.
- `-w`/`w` widens the output to 132 columns, and giving it twice removes the limit (`--width N` sets it). Otherwise output to a terminal is cut at its width.
- `ps -o help` (or `ps L`) lists every column with a description; `--help` prints a summary.

**Columns.**
- **Ids:** `pid ppid pgid sid tpgid lwp nlwp uid ruid user ruser gid rgid group rgroup`. User and group names come from `/etc/passwd` and `/etc/group`.
- **Terminal and state:**
  - `tty`;
  - `s`: the Unix state, `R`, `S`, `D` (an uninterruptible sleep), `T` (stopped), `t` (stopped by its debugger) or `Z` (zombie);
  - `stat`: the state plus BSD flags, `s` (session leader) and `+` (in the terminal's foreground group).
- **Commands and times:**
  - `comm` and `args`: zombies show `[name] <defunct>`, and processes without arguments `[name]`;
  - CPU time: `time`, `times`, `bsdtime`;
  - since the start: `etime`, `etimes`;
  - start time: `stime`, `start`, `lstart`, all in UTC;
  - CPU use: `%cpu`, the CPU time divided by the time since start, as in procps, and `c`, its integer form.
- **Memory:** `%mem`, `rss`, `vsz`, `sz`, `swap` (KiB in swap), and the fault counts `majflt` (faults that read a file or swap), `minflt` and `cow` (copy-on-write copies), from the `swap_kib`, `maj_flt`, `min_flt` and `cow` fields of `/proc/<pid>/status`.
- **Scheduling:** `psr` (the CPU it last ran on) and `wchan` (the kernel's wait reason: `wait4`, `tty read`, `socket`, `pipe-read`...).
- **Signals and mask:** `pending`, `blocked`, `ignored` and `caught` (Linux-style hex masks), and `umask`.
- **Eunuchs only:** `syscalls` (system calls made) and `switches` (times scheduled).
- **Fixed values:** the scheduler has no priorities, so `pri`, `ni` and `cls` show 80, 0 and `TS`. `f` is 4 for a process running as root and 0 otherwise. `addr` is `-`.

**Where the data comes from.**
- `/proc/<pid>/status`, including the fields the kernel adds for `ps`: `ustate`, `start_ms`, `cpu_ms`, `vsz_kib`, `tty`, `tpgid`, `psr`.
- `/proc/<pid>/cmdline` for the arguments.
- `/proc/meminfo` for `%mem`, `uptime_ms()` and `time()` for elapsed and start times.

Only processes are listed. Kernel threads are in `/proc/threads` and the monitor's `ps`.

### The editor: vi and emacs

`edit` (`user/bin/edit/`, about 6,000 lines) is one program with two personalities. The disk image has `/bin/edit` and the hard links `/bin/vi`, `/bin/view`, `/bin/emacs` and `/bin/em`; `main.c` looks at the basename of `argv[0]`: `vi` (also `vim` and `ex`, if you make such links) starts the vi personality, `view` starts it read-only, and every other name, `edit` included, starts the emacs personality.

**The shared core.**

| File | What it does |
|---|---|
| `buffer.c` | A buffer is a growable array of lines (no newline stored), a cursor (line, byte offset), a name and path, and undo/redo stacks. Buffers form a list, so several files can be open. Every edit records an insert or delete; records of one command share a group, which `u`/`C-_` undoes as a unit and redo replays. Loading splits on `\n` (a CR stays visible as `^M`); a file without write permission opens read-only. Saving writes `DIR/.NAME.edit<pid>` and `rename`s it over the file, keeping the old file's mode (new files get 0644); if the temporary file cannot be created, it writes in place. Every saved line ends in `\n`. The syntax is chosen by name: C (`.c .h .cc .cpp .S .js .java`), make (`Makefile`, `makefile`, `*.mk`), Python (`.py`), shell (`.sh .esh`, `eshrc`, `.eshrc`, `esh_profile`), or by a `#!` first line (Python if it mentions `python`, otherwise shell). |
| `term.c` | Opens `/dev/tty` (falling back to fd 0 if it is a terminal), switches to raw mode (no `ICANON`, `ECHO`, `ISIG`, `IEXTEN`, `ICRNL`, `IXON`; `VMIN` 1) and the alternate screen, and restores both on exit. Keys are decoded from escape sequences: arrows, Home/End, PgUp/PgDn, Insert, Delete, Shift-Tab, Ctrl- and Alt-arrows. A lone ESC is recognized when no byte follows within 150 ms; ESC followed quickly by a key is Meta+key. `^Z` restores the terminal and stops the process; on `SIGCONT`, and on `SIGWINCH` when the window is resized, the size is re-read and the screen redrawn (`K_RESIZE`; a signal in the middle of a key's escape sequence waits until the sequence is read, and a resume or resize is reported before the next byte is read, so the first key after `fg` or a resize is never lost). The size comes from `TIOCGWINSZ`, overridden by `LINES`/`COLUMNS`. |
| `display.c` | Draws the visible lines with soft wrap (no horizontal scrolling), optional line numbers, tabs expanded, control characters as `^X`, and an optional whitespace view. Syntax highlighting for C (keywords, types, preprocessor lines, strings, numbers, `//` and `/* */` comments, the only state carried across lines), shell and make (`#` comments, `$var`/`$(...)`/`${...}`, make targets) and Python (keywords, `#` comments). Search matches and the visual selection or emacs region are highlighted. The bottom rows are the status or mode line and a message line (errors in red). |
| `prompt.c` | The bottom-line prompt used for `:`, `/`, `M-x`, file names and so on: cursor keys, `^A`/`^E`, `^U`/`^K`/`^W`, a 32-entry history per kind of prompt (Up/Down), and Tab completion of file names, or of command names for `M-x`. Also `run_shell_command`: `fork` and `/bin/sh -c CMD` with stdin from `/dev/null` and stdout and stderr captured through a pipe. |
| `search.c` | Searching and substitution with the libc's POSIX regular expressions (basic syntax, with GNU extensions such as `\+`, `\?`, `\<` and `\>`, and alternation), case folding by `ignorecase` and `smartcase` (with `ignorecase` on, a search ignores case unless its pattern has a capital; vi starts with `ignorecase` off, as Vim does, and emacs turns it on, as `case-fold-search`), wrapping around the end of the buffer. Replacements understand `&` and `\0` (the match), `\1`–`\9` (groups), `\n` (a line break) and `\X` for a literal `X`. |

**vi** (`vi.c`). `vi [-R] [+N | + | +/PATTERN] [FILE...]`; `view` is `vi -R`. Every file named becomes a buffer.

- **Normal mode.** An optional register (`"a`) and count, then a command. A count before `i a I A o O` repeats the inserted text, as in Vim (`3ihello` Esc inserts `hellohellohello`; `2o` opens two lines): `insert_count` replays the keys typed in insert mode.
  - Motions: `h j k l`, `w b e W B E ge gE`, `0 ^ $ g_ |`, `gg G H M L`, `{ }`, `%` (brackets), `f F t T ; ,`, `n N * #`, `+ - Enter`, and marks `'x` and `` `x `` (`''` and two backquotes go back to the previous position).
  - Operators `d c y > < gu gU g~`, each with a motion, doubled (`dd`, `guu`, `g~~`) or with a text object: `iw aw iW aW`, quotes `i" a" i' a'` and ``i` a` `` (one line only), brackets `i( a( ib i{ a{ iB i[ a[ i< a<`, and paragraphs `ip ap`.
  - Changes: `x X D C s S r R J gJ ~ p P`, `i a I A o O` (with autoindent), `.` to repeat the last change, `&` to repeat the last `:s`.
  - `u` and `^R` undo and redo; `m` sets a mark (`a`–`z`); `q`*x* records keys into a register and `@`*x* / `@@` replays them; `ZZ`, `ZQ`.
  - Scrolling: `^F ^B ^D ^U ^E ^Y`, `zz zt zb`; `^G` shows the file position, `^L` redraws, `^Z` suspends.
- **Insert mode.** Typing (UTF-8 included), Enter with autoindent, Backspace (joins lines at column 0), `^W`, `^U`, `^R`*x* to insert a register, `^V` for a literal key, Tab (spaces to the next `shiftwidth` with `expandtab`), arrows. `R` is replace mode, where Backspace restores what was overwritten.
- **Visual mode.** `v` (characters) and `V` (lines), `gv` to start again at the previous selection's end, `o` to swap ends, motions and text objects to extend it, and `d x y c s > < ~ u U J r p P D X C S R` to act on it. `:` starts an ex command for `'<,'>`.
- **Registers.** The unnamed register and `"a`–`"z`; `"0` holds the last yank. Yanks and deletes go to the unnamed register as well. Macros are stored in the same registers.
- **Ex commands.** Addresses are numbers, `.`, `$`, `%`, `'x`, `'<`, `'>`, `/pat/`, `?pat?` and `+N`/`-N` offsets, two at most, separated by `,` or `;`.
  - Files: `:w [file]` (as in Vim, writing to another file writes a copy and the buffer keeps its name, unless it had none; an existing file needs `:w!`), `:w!`, `:wq`, `:x`, `:q`, `:q!`, `:wa`, `:qa`, `:wqa`, `:e file`, `:e!`, `:r file`, `:r !cmd`, `:f [name]`.
  - Editing: `:s/pat/rep/[gi]` (any punctuation delimiter; `:s` and `:&` repeat), `:g/pat/cmd` and `:v` (or `:g!`) with `d` or `s` as the command, `:d [x]`, `:y [x]`, `:m addr`, `:t addr` (`:co`), `:j`, `:>`, `:<`, `:=`, `:normal keys`.
  - Shell: `:!cmd` runs a command; `:{range}!cmd` filters the lines through it.
  - Buffers: `:bn`, `:bp`, `:ls` (`:buffers`), `:b N` or `:b name`, `:bd`.
  - Settings: `:set` with `number`/`nu`, `autoindent`/`ai` (on), `ignorecase`/`ic`, `smartcase`/`scs` (on), `hlsearch`/`hls` (on), `list`, `expandtab`/`et` (on), `tabstop`/`ts` (8), `shiftwidth`/`sw` (4) and `syntax`/`syn` (on), with `no` prefixes; `:set` alone shows them. `:noh`, `:syntax on|off`, `:help`, `:version`, `:stop`.
- **Read-only** (`view`, `-R`, or an unwritable file): insert commands warn, and `:w` refuses (E45) unless forced with `!` or given another file name.

**emacs** (`emacs.c`). `emacs [+LINE] [FILE...]` (also `em` and `edit`); with no file it starts in `*scratch*`. A lone ESC (one `term.c` reports because no byte followed within 150 ms) is a Meta prefix, as in Emacs: `cmd_getkey` shows `ESC-` and ORs `K_META` into the next key, so `ESC x` is `M-x` at any typing speed; `ESC C-g` cancels.

- **Movement.** `C-f C-b C-n C-p` and arrows, `C-a C-e` and Home/End, `M-f M-b` (and Ctrl/Alt-arrows) by word, `M-a M-e` (also `M-{ M-}`) by paragraph, `C-v M-v` and PgDn/PgUp, `M-< M->`, `M-g g` (goto line), `C-l` (recenter: middle, top, bottom).
- **Editing.** `C-d`/Delete, DEL/`C-h`, `M-d`, `M-DEL`, `C-k` (with `C-u N`, N whole lines), `C-o`, `C-t`, `M-t`, `M-u M-l M-c`, `C-q` (quoted insert), `M-\` and `M-SPC`, Tab (indent like the previous line, deeper after `{`, `:` or `(`; spaces only; while the region is showing, indent each non-blank line it touches by four spaces or `C-u N` steps instead), Shift-Tab (outdent the line, or each line the region touches, by four columns or `C-u N` steps; a tab goes whole, so Makefile recipe tabs survive; both keep the region active so they can be repeated, and each is one undo step), RET and `C-j` (keep the indentation). Numeric arguments with `C-u` (4, 16, ..., or `C-u` and digits, `-` negating) or `M-` digits.
- **Kill ring.** `C-k`, `C-w`, `M-d`, `M-DEL` and `M-w` save text in a 16-entry ring; consecutive kills append to one entry. `C-y` yanks the newest; `M-y` right after a yank replaces it with the next older entry.
- **Mark and region.** `C-SPC` (or `C-@`) sets the mark, which makes the region active and highlighted; `C-g` deactivates it. `C-x C-x` exchanges point and mark, `C-x h` marks the whole buffer, `C-x C-u`/`C-x C-l` change the region's case. Region commands need an active region.
- **Search and replace.** `C-s`/`C-r` search incrementally (ignoring case unless the string has a capital: emacs starts with `ignorecase` and `smartcase` on): each key extends the string, `C-s`/`C-r` again finds the next or previous match, and pressing it again after a failing search wraps around the buffer. `C-w` adds the next word, DEL backs up, RET or ESC stops at the match, `C-g` returns to the start, and any other key ends the search and runs. `M-%` is query-replace from point to the end: `y`/SPC replaces, `n`/DEL skips, `!` replaces the rest, `.` replaces and stops, `?` shows help, anything else quits. The whole replacement is one undo step.
- **Files and buffers.** `C-x C-f` find file (prompt starts in the current file's directory, Tab completes), `C-x C-s` save, `C-x C-w` write as, `C-x s` save some buffers, `C-x i` insert file, `C-x C-v` revert, `C-x b` switch buffer, `C-x k` kill buffer, `C-x C-b` list buffers, `C-x Left`/`Right` cycle buffers, `C-x =` show the character and position, `C-x C-c` quit (asking about modified buffers).
- **Undo.** `C-_` (most terminals send it for `C-/` too) and `C-x u` undo, `M-_` redoes. Each command is one undo step, except that typing groups up to about 20 keys.
- **Other.** `M-!` runs a shell command (one-line output goes to the echo area, longer output to a `*Shell Command Output*` buffer), `C-z` and `C-x C-z` suspend, `C-g` cancels.
- **`M-x` commands** (Tab completes the names): `goto-line`, `query-replace`, `query-replace-regexp`, `replace-string`, `replace-regexp`, `save-buffer`, `write-file`, `find-file`, `insert-file`, `kill-buffer`, `switch-to-buffer`, `list-buffers`, `save-some-buffers`, `revert-buffer`, `undo`, `undo-redo`, `set-mark-command`, `exchange-point-and-mark`, `mark-whole-buffer`, `display-line-numbers-mode` (also `linum-mode`; per buffer, on by default in the programming modes: the command loop sets `b->numbers` from `b->syntax` until the user toggles it, which sets `b->numbers_set`), `whitespace-mode`, `font-lock-mode`, `hl-search-mode`, `toggle-case-fold-search`, `count-words`, `what-line`, `shell-command`, `isearch-forward`, `isearch-backward`, `beginning-of-buffer`, `end-of-buffer`, `upcase-region`, `downcase-region`, `kill-region`, `copy-region-as-kill`, `yank`, `delete-trailing-whitespace`, `set-tab-width`, `indent-tabs-mode`, `suspend-emacs`, `save-buffers-kill-emacs`, `kill-emacs`, `help`, `describe-bindings`, `version`. The `-regexp` variants use basic regular expressions, with `&` and `\1`–`\9` in the replacement.
- **Mode line.** `-UUU:**-  NAME  Top|Bot|All|NN%  L<line> C<column>  (C|Shell-script|Makefile|Python|Fundamental)`; `**` means modified and `%%` read-only.

**Under QEMU.** With `-nographic`, as `make run` uses, QEMU multiplexes the serial console and its own monitor. The escape is `Ctrl-^` (`-echr 30`): `Ctrl-^ X` quits QEMU, so `C-a` is beginning-of-line in emacs. `Ctrl-]` still enters the kernel monitor: the console takes it before the terminal line discipline, whatever mode the editor has set.

**Not available.** One window per screen (no `C-x 2`, `:split`), no visual block mode, no `fill-paragraph` (`M-q` says so), no keyboard macros in emacs, no syntax highlighting beyond C, shell, make and Python, no wide-character display widths (every UTF-8 character counts as one column), no auto-save, backup files or detection of changes made by others, and undo granularity of a whole command (or a run of typed characters, backspaces included).

### terminfo (`term.h`)

`user/lib/term.c` reads `/etc/terminfo` (`user/etc/terminfo`, about 16 entries: dumb, ansi, vt100, vt102, vt220, the xterms, linux, screen and tmux) at run time, in terminfo source form; there is no compiled database or `tic`. `setupterm` finds the entry whose names include `$TERM`, collects its capabilities (booleans, numbers and decoded strings, at most 320) and merges `use=` entries under it (a capability already given, or cancelled with `name@`, wins). If the file can't be read, a built-in ANSI entry stands in for every terminal but dumb. `lines` and `cols` are then replaced by `TIOCGWINSZ`, `$LINES` and `$COLUMNS`. `tparm` is a stack machine for the whole `%` language (`%p`, `%P`/`%g` variables, `%{n}`, `%'c'`, arithmetic and logic, `%i`, `%?…%t…%e…%;`, printf-style `%d %o %x %X %s %c`) into a static 1 KB buffer; `tputs` drops `$<n>` padding. The termcap calls map two-letter names to terminfo ones with a table.

### curses (`curses.h`)

`user/lib/curses.c` (about 1500 lines) is the usual curses API on terminfo, for full-screen programs (`top`). Only programs that call it link it in (libc is an archive).

- **The terminal.** `initscr` calls `setupterm` and looks up the capabilities once; everything sent comes from them (`cup`, `clear`, `el`, `sgr0` and the attribute strings, `setaf`/`setab`, `civis`/`cnorm`, `smcup`/`rmcup`, `smkx`/`rmkx`, `bel`/`flash`). A terminal without `cup` is refused. `COLORS` comes from `colors` (0 without `setaf`); `COLOR_PAIRS` is 256.
- **Windows.** Each window has its own cells and a dirty flag per line; a subwindow (`derwin`, `subwin`) points into its parent's cells, and writing through it marks the parent's lines too. `wnoutrefresh` copies a window's dirty lines into `newscr`; `doupdate` compares `newscr` with `curscr` (what the terminal shows) and sends the differing cells in runs (gaps under 6 cells merged), using `el` for blank line ends and never writing the bottom-right cell of a terminal that would scroll (`am` without `xenl`), all in one `write`. `touchwin` and friends set the dirty flags; `clearok`/`wclear`/`redrawwin` repaint everything.
- **Characters.** `chtype` is an `unsigned long`: the Unicode code point in the low 32 bits, attributes above (`A_BOLD`, `A_DIM`, `A_UNDERLINE`, `A_REVERSE`, `A_BLINK`, `A_ITALIC`, `A_INVIS`) and `COLOR_PAIR(n)` in bits 40–47. `addstr` takes UTF-8. Colors beyond what the terminal has: 8–15 on an 8-color terminal show as 0–7 in bold. The `ACS_*` characters are Unicode (ASCII with `$CURSES_ASCII`).
- **Keys.** With `keypad`, `getch` matches an escape sequence against the entry's key strings (`kcuu1`, `kf1`, ...) first, then the usual CSI and SS3 forms, waiting `ESCDELAY` (300 ms, or `$ESCDELAY`) after Esc to tell a lone Esc from a sequence. `echo` is curses' own: the terminal's `ECHO` is off from `initscr`. `wgetnstr` reads a line with erase and kill.
- **Size.** From `TIOCGWINSZ`, else `$LINES`/`$COLUMNS`, else the entry. curses catches SIGWINCH (without `SA_RESTART`, so a waiting `poll` wakes); `getch` then resizes `newscr`, `curscr` and `stdscr` (`resize_term`) and returns `KEY_RESIZE`.
- **Job control.** `Ctrl-Z` (SIGTSTP) restores the terminal before stopping; on SIGCONT the screen is redrawn and `KEY_RESIZE` is pushed.

The supported calls are listed in `curses.h`.

### Terminal commands: termutils

`user/bin/termutils.c` is one binary linked as `stty`, `tput`, `clear`, `reset` and `resize` (`TERMUTILS_LINKS`). `stty` keeps a table of every flag (with the multi-bit fields `csN`, `crN`, `tabN`, ...), control character and speed, and prints `-a` in Linux's format, wrapped to the window; `-g` is `iflag:oflag:cflag:lflag:cc0:...` in hex. `stty size`/`rows`/`cols` use `TIOCGWINSZ`/`TIOCSWINSZ`. `tput` runs a string capability through `tparm` (numeric arguments as numbers, others as strings) and `tputs`; `reset` sets `stty sane` modes and sends `rs1`/`rs2`/`rs3` (or `is*`) and `clear`. `resize` asks the cursor position at the far corner (`ESC [ 6 n`) with `VMIN` 0, `VTIME` 20, and sets the size.

### The memory tools: top, vmstat, free, pmap, fincore, dropcache, swapon

**`top`** (curses). The header shows uptime, process counts (running and blocked) and the CPUs; then a bar per CPU (busy % since the last refresh: green, yellow above 50, red above 85, with smooth eighth-block ends); a **Mem** bar (programs in green, page cache plus swap cache in blue, of total memory less reserved) and a **Swp** bar (magenta); a **Paging** line (faults/s, major faults/s, swap-ins and swap-outs per second, dirty pages); then the process table: PID, USER (the effective user), S, CPU%, MEM%, RES, SWAP, MAJ/s, TIME+, COMMAND, with the sort column underlined, the selected row reversed, running processes bold, and swap and high-CPU cells colored; a key bar at the bottom.

| Key | Does |
|---|---|
| `P` `M` `S` `T` `N` | Sort by CPU, memory, swap, time or pid (the same key again reverses) |
| arrows, PgUp/PgDn, Home/End | Move the selection |
| `k` | Kill the selected process (asks for a signal; default 15) |
| `/` | Filter commands by a substring |
| `c` | Command lines or names |
| `t` | Kernel threads (`/proc/threads`) instead of the processes, or back |
| `+` `-` | Change the delay; space refreshes now |
| `h`, `?`, F1 | A help box |
| `^L` | Redraw |
| `q`, Esc, `^C` | Quit |

Options: `-d SECONDS`, `-o cpu|mem|swap|time|pid` (any other field is a usage error), `-b` (batch: plain-text frames on standard output, no terminal needed), `-n FRAMES`. It reads `/proc/stat`, `/proc/vmstat`, `/proc/<pid>/status` and `cmdline`, and `/etc/passwd`.

**`vmstat [-w] [DELAY [COUNT]]`** prints a line per interval (the first one since boot) with: procs `r` `b`; memory `free`, `cache`, `swpd` (KiB; `-w` adds `swpcache`); swap `si` `so` (KiB/s); faults `min` `maj` (/s); reclaim `scan` `free` (/s); cpu `us` `sy` `id` (user, system and idle, % of all CPUs, from the `user_ms`, `system_ms` and `idle_ms` of each CPU in `/proc/stat`). The default table fits in 71 columns. The header repeats every 20 lines. `vmstat -s` lists every `/proc/vmstat` counter with what it means.

**`free [-k|-m|-g|-h] [-w] [-s SECONDS [-c COUNT]]`**: a `Mem:` line with total (RAM less reserved), used (total − free − cache), free, cache (file cache plus swap cache) and available (free plus clean cache), and a `Swap:` line with total, used and free. `-w` splits the file cache from the swap cache.

**`pmap [-q] PID...`** shows `/proc/PID/maps` as a table: Address, Kbytes, RSS, Swap, Dirty, Mode, Kind, Mapping (`[ text ]`, `[ heap ]`, or `shared+0x0 /path` for a file), then totals, overall and by kind (`-q` leaves out the totals by kind). The maps file is read whole, however long, and the kinds are kept in a growing array.

**`fincore [-v] FILE...`** maps each file without touching its pages and asks `mincore` which are in the page cache: RES, PAGES, OF, SIZE, FILE. `-v` draws a 64-cell strip of the file (`#` that part all cached, `+` some, `.` none).

**`dropcache`** (root) writes `/proc/drop_caches` and reports how many KiB were dropped and how many are still cached.

**`swapon` / `swapoff`**: `swapon` alone shows the swap in use (VOLUME, LABEL, SIZE, USED, PEAK, USE%); `swapon VOLUME` or `swapon -a` turns swap on; `swapoff [VOLUME]` turns it off, bringing every swapped-out page back first. `VOLUME` is `swap`, `disk0p5` or `/dev/disk0p5`, by default `swap`. Errors are explained: `ENOMEM` means the swapped-out pages do not fit in memory (swap stays on); `EPERM`, root only.

### eutils

`eutils` (`user/bin/eutils.c`) is one binary. `main` takes the basename of `argv[0]` and dispatches with a chain of `strcmp`s. The disk image has `/bin/eutils` plus one hard link per name in `EUTILS_LINKS`, made by mkfs's `/path=@/existing` syntax. An unknown name prints `eutils: unknown tool 'X'` and exits with 2. Running `/bin/eutils` directly ends up there too. Which tool runs depends on the name alone; each tool checks its own arguments and prints its own usage message (exit 2).

### The text, file and system tools

Three more multi-call binaries, dispatched on the basename of `argv[0]` like `eutils`, plus three standalone programs. They follow GNU coreutils, findutils and procps where the options overlap, read the files named (standard input with none, or for `-`), report errors as `PROG: WHAT: MESSAGE` on stderr, and exit with the conventional statuses (`cmp`, `test` and `expr` use 0, 1 and 2 as POSIX says; `timeout` 124 for a timeout and 125-127 for its own failures; `xargs` 123-127; `gzip` 1 for errors and 2 for warnings). The libc pieces they needed are `fnmatch.h`, `pwd.h` and `grp.h`.

- **`textutils`** (`user/bin/textutils.c`). `sort` reads every line into memory and sorts with `qsort`; keys compare in order, then (without `-u`) the whole line bytewise, then the input order, so the result is stable and `-u` keeps the first of each run of equal lines. `-n` compares with `strtod`. Without `-t`, fields are separated by runs of blanks and a key starts at its first non-blank; `-b` without `-k` skips the blanks at the start of the line. `uniq -d -u` writes nothing. `tr` builds a 256-entry map from the expanded sets (ranges, `[:class:]`, `[c*n]` with `c` possibly an escape and `n` octal after a leading 0, octal and C escapes); `SET2` is padded with its last character. `rev`, `fold` and `expand` count a UTF-8 sequence as one column. `od` lines up every `-t` type in the same columns and replaces repeated 16-byte lines with `*` (unless `-v`). `xxd -b` dumps binary digits (6 bytes a line); `xxd -r` reads the normal and the `-p` dump and, like xxd, writes over an output file in place (opened without `O_TRUNC`), so it can patch one. `md5sum` and `sha256sum` are implemented in the file; `cksum` is the POSIX CRC (polynomial 0x04C11DB7, length appended).
- **`sed`** (`user/bin/sed.c`) compiles the script into an array of commands (with `{` pointing to its `}`, and branches to their labels), then runs it once per line with a one-line lookahead for `$`. Regexes go to libc's `regcomp`: basic by default (with `\+ \? \|`), extended with `-E`; `\n` and `\t` in a regex are turned into the characters first. An empty regex means the last one used. Ranges keep their state in the command, as in GNU (`ADDR1,ADDR2` where `ADDR2` is a line number not past `ADDR1` matches one line; a regex `ADDR2` is checked from the next line). `-i` writes to `FILE.sedXXXXXX` beside the file, keeps the mode, and renames it over the original (after renaming the original to `FILE` + `SUFFIX` if there is one); `-i` and `-s` restart line numbers and `$` for each file. GNU behaviours: `n` and `N` on the last line print the pattern space and quit; `a`, `i` and `c` take one-line text; `s///` with `\U \L \u \l \E`; `y` understands `\\ \n \t \DELIM` (and `\r \a \f \v`); `F` prints the input file name, `v` does nothing, and `e` (and the `s///e` flag) runs a command through `/bin/sh -c` on a pipe, inserting its output or replacing the pattern space with it. The `t` flag is reset whenever a line is read, by `n` and `N` too (POSIX).
- **`find`** (`user/bin/find.c`) parses the expression into a tree (`-o` binds looser than the implicit `-a`; `!` and `( )`), appends `-print` when it has no action, and walks the tree depth first with `lstat`, so a symbolic link is a link (`-type l`, `%y` `l`, `%l` its target) and is not descended into; with `-L` (or `-follow`) it uses `stat`, and `-H` only for the paths named. Following links can lead into a loop: it keeps the (device, inode) of each directory on the current path and reports a repeat (`File system loop detected`) instead of descending. It reads a directory's names before descending, so `-delete` and `-exec` can change it. `-exec ... {} +` gathers up to 1000 paths (or 32 KiB) per run. `-mtime` counts whole days, `-mmin` minutes rounded up, `-size` units rounded up (an unknown unit is an error). `-ls` adds ` -> target` for a symbolic link. `-perm` takes octal modes only.
- **`xargs`** (`user/bin/xargs.c`) splits standard input at blanks and newlines with `'...'`, `"..."` and `\` quoting (or at NULs, a delimiter, or lines), and runs the command (`echo` by default) when `-n`, `-L` or the 64 KiB `-s` limit is reached and at the end. With `-I STR` each line is one item and every `STR` in the arguments is replaced (`-i` alone is `-I {}`, `-l` alone `-L 1`: their values are optional and attached, so `xargs` parses its options itself rather than with `getopt`). With `-x`, a command line that would need splitting, or a single item that does not fit, is an error. Commands get `/dev/null` as standard input. `-P N` runs up to N at once. A command that exits 126 or 127 (could not be run, not found) stops `xargs` at once with that status, as in GNU.
- **`fileutils`** (`user/bin/fileutils.c`). `du` counts `st_blocks` (in KiB; `-b` sizes in bytes) and a file with several links once. `dd` copies `ibs`-sized reads into `obs`-sized writes (with `bs=`, each read is written as it came, in as many writes as that takes) and prints the record counts and rate on stderr; `seek=` (without `conv=notrunc`) cuts the output file at the seek point first, as GNU dd does. With `conv=noerror` a failed read is counted as a partial record and stepped over with `lseek` (zeros in its place with `sync`); 16 failures in a row stop it. `du` does not follow links inside the trees it walks. `realpath` and `readlink -f` resolve symbolic links with libc's `realpath`; without `-e` the last component may be missing (`-m`: any may). For a missing path they resolve the longest prefix that exists (following a dangling link where it stops, up to 40 times) and add the rest with `.`, `..` and repeated slashes taken out. `readlink` alone prints a link's target. `truncate -s` takes a size with an optional `+ - < > / %` and a `K M G T` (powers of 1024, or of 1000 with `KB MB ...`) suffix; `-r` copies another file's size; it creates missing files unless `-c`; a file that cannot be `stat`ed for another reason is an error. `mktemp` fills the template's `X`s itself (any number from three, from 62 letters and digits) and creates the name with `O_EXCL` or `mkdir`, retrying on `EEXIST`, so an existing file is never replaced; `-u` only checks with `lstat`. `chgrp -R` uses `lstat` and neither follows nor changes links inside the tree (there is no `lchown`). `seq -f` accepts only a format with exactly one floating-point conversion. Usage errors exit 1, except for `test`, `[` and `expr` (2). `df` reads `/proc/mounts` and `statfs`es each mount (skipping those with no blocks, devfs and procfs, unless `-a` or named); `-h` human sizes, `-i` inodes, `-T` the type. `mount` alone lists the mounts; `mount [-t TYPE] [-o rw] SOURCE DIR` calls `mount(2)` (the type defaults to `efs`, or `proc`/`devfs` for those sources); the kernel has no mount options, so `-o` accepts only `rw` and `defaults`. `umount` takes a directory or a mounted source; a source mounted in several places is refused with the list of its directories. `file` reports symbolic links (`broken` when the target is missing). `file` recognises ELF (class, type, machine, static or dynamic, debug info, stripped), compressed and archive formats by their magic numbers, and ASCII and UTF-8 text (scripts by `#!`, C and assembler by suffix). `test` and `[` follow POSIX's rules by argument count, then parse `! -a -o ( )` by precedence. `printf` reuses the format until the arguments are used up and accepts `'c` for a character's code.
- **`sysutils`** (`user/bin/sysutils.c`). `pgrep`, `pkill`, `pidof` and `killall` read `/proc/<pid>/status` and `cmdline`; `pgrep` patterns are extended regexes matched against the name (`-f`: the command line), `pidof` and `killall` names match the process name or `argv[0]`'s last component exactly, and none of them matches itself (`pkill` also spares its parent). `pkill -c` signals and prints how many it signalled, and exits 1 if none could be; `pgrep` refuses `pkill`'s `-s` and `-e`. `killall` takes `-WORD` as a signal if it names one, and otherwise reports an unknown signal (digits, capitals) or an unknown option. `nohup` with nothing to run (or only `--`) is a usage error. `timeout` polls the child every 10 ms and signals it at the deadline (SIGCONT too), with SIGKILL after `-k`. `time` (the program; esh's `time` keyword is separate) runs the command and reaps it with `wait4`, whose `rusage` gives the user and system time of the command and everything it ran; `-p` is POSIX's format and `-v` GNU's long report (also the largest resident set, faults and context switches). `uptime` prints the time, the time since boot, the users (sessions with a terminal, counted from `/proc`: there is no utmp) and the load average (`getloadavg`); `-p` and `-s` as in procps. `hostname NAME` writes `/etc/hostname`. `cal` highlights today when writing to a terminal. `watch` runs the command with `sh -c`, captures its output and redraws the screen; `-c COUNT` (an Eunuchs extra) stops after COUNT runs.

### The larger tools: awk, bc, diff, tar, gzip

Five standalone programs, each a single file in `user/bin/`.

- **`awk`** (`awk.c`) is a tree-walking interpreter. The lexer decides whether `/` starts a regex from the token before it, and calls a name followed directly by `(` a function call (as POSIX requires). The recursive-descent parser follows POSIX's precedence, with `print`'s `>` taken as redirection unless it is inside parentheses and `cmd | getline` binding tighter than comparisons. Values are cells with a number, a string, or both ("strnum": input that looks numeric), and comparisons are numeric only when both sides are numbers or strnums. Integral numbers print as integers; others with `CONVFMT` (in strings) or `OFMT` (in `print`). Fields split lazily: `$0` is kept as a string and split on first use; assigning a field or `NF` rebuilds `$0` with `OFS` on the next read. User functions take scalars by value and arrays by reference; a parameter given an unused variable can become an array in the callee and so in the caller. `next`, `nextfile` and `exit` unwind with `longjmp`; an `exit` in `BEGIN` or the main rules still runs `END`. Output and `getline` streams (files, and commands through `/bin/sh -c` on a pipe, since the libc has no `popen`) stay open until `close`. Regexes, literal or dynamic, are compiled once with `regcomp(REG_EXTENDED)` and cached. `RS` of one character is literal; a longer `RS` is a regex (as in gawk and mawk): text is read a line at a time into a per-stream look-ahead buffer, and a match counts once text follows it (or at the end of the input), since a longer match might need more; `RT` gets the matched text, for every kind of `RS`. `printf` writes the formatted text with its length, so `%c` of 0 writes a NUL (strings themselves are C strings, so `sprintf` stops there). An input file that cannot be opened is reported and skipped, and the exit status is 2 at the end, as in gawk. Where BWK awk and gawk disagree, it follows POSIX and gawk: `substr` counts from a start before 1, `cmd | getline` increments `NR`, and `1e20` prints as `100000000000000000000`.
- **`bc`** (`bc.c`) keeps numbers as little-endian decimal digit vectors with a scale, and does schoolbook multiplication and long division; `sqrt` is Newton's method on integers. The result scales follow POSIX (`*`: at most `max(scale, the operands' scales)`, `/` and `sqrt`: `scale`, `%`: `max(scale + scale(b), scale(a))`, `^`: `min(scale(a) * n, max(scale, scale(a)))`). `ibase` 2 to 16 applies when a number literal is evaluated, so `ibase=16; FF` works; as in GNU bc, a digit not below `ibase` counts as `ibase`−1 except in a one-digit constant (`1A` is 19 in base 10, `A` is 10); `obase` over 16 prints space-separated decimal groups. Lines longer than 70 characters break with a backslash. Statements execute as soon as they are complete, so it works interactively; `quit` takes effect when it is parsed (POSIX), `halt` when executed. Newlines may precede an `else` (GNU) inside braces and functions and in input that is not a terminal; at the top level of a terminal the parser does not read past the newline, so the `if` runs at once. A parenthesized assignment, `(x = 5)`, prints its value. Functions have dynamic scope: calling one saves the values its parameters and `auto` names had and restores them on return. The `-l` library (`s c a l e j`) is written in bc inside `bc.c` (its one `print`, `l`'s complaint about an argument not above 0, goes to standard error) and works at `scale + 10` with argument reduction (halving for `e`, square roots for `l`, the half-angle formula for `a`, multiples of 2π for `s`); at `scale=20` and `50` its results match GNU bc's digit for digit.
- **`diff`** (`diff.c`) reads both files into memory, numbers each distinct line (after the `-i`/`-b`/`-w` normalisation) through a hash table, and runs Myers' O(ND) algorithm in its linear-space divide-and-conquer form, after taking off the common prefix and suffix, so the edit script is always minimal. Changes are grouped into hunks with `ctx` lines of context (merged when their context would touch) for `-u` and `-c`. `-B` drops a change whose lines are all empty (all white space, with `-b` or `-w`), as GNU diff does. The `diff ...` line before each file of a directory comparison repeats the options, a separate `-U N` or `-C N` number included. A file with a NUL in its first 8 KiB is binary (`Binary files A and B differ`), unless `-a`. Two directories compare entry by entry in sorted order (`Only in`, `Common subdirectories`), recursively with `-r`; `-N` treats a missing file as empty.
- **`tar`** (`tar.c`) writes POSIX ustar: 512-byte headers with octal fields and a checksum, names split into prefix and name where they fit, and a GNU `././@LongLink` entry where they don't; the archive ends with two zero blocks and is padded to 10 KiB records. A file with several links is stored once and as a link after that; a symbolic link is stored as one (type `2`, its target as the link name; a GNU `K` entry for a long target) and made again with `symlink` on extraction, unless `-h` follows it. Reading also takes pax `path` headers. `-z` puts `/bin/gzip` between the archive and tar through a pipe (and a gzip file is recognised without `-z` when reading); extraction refuses names with `..`, takes off a leading `/`, restores modes and times (directories last, after their contents), and the owner when run by root. As in GNU tar, root gets modes as archived, while others (without `-p`) lose the setuid, setgid and sticky bits and have the umask applied. `-v` names go to stdout, or stderr when the archive (`-c`) or the data (`-xO`) is on stdout.
- **`gzip`** (`gzip.c`) compresses with LZ77 over a 32 KiB window: 3-byte hashes into chains, lazy matching (a match is taken only if the next position has no longer one), and the zlib-style limits per level (`-1` to `-9`, default 6). Every 16K symbols, or when the window slides, it ends a block: dynamic Huffman codes (built by repeatedly pairing the two smallest weights, with the frequencies flattened and the codes rebuilt if a code would be longer than 15 bits), or a stored block when that is smaller. Its output is within a fraction of a percent of GNU gzip's size at the same level. Decompression streams through a 32 KiB window with canonical-code tables, checks the CRC-32 and length of every member, and reads concatenated members. `gunzip -N` names the output from the name stored in the header (its last component, in the input's directory) and sets its time from the stored one; by default (`-n`) the name comes from the input's. Without `-f` or `-c`, symbolic links and files with several links are left alone, as in GNU. Warnings (these, an unknown suffix, an existing output, trailing garbage) give exit status 2 unless there was an error (1), and `-q` silences them all.

### Network programs

All of them use the BSD socket API from `net.c`, with `resolve_host` for names (`localhost` → 127.0.0.1; `host` or `gateway` → 10.0.2.2; otherwise dotted-quad only).

- **`httpd`**: binds port 80 (`-p`) with `SO_REUSEADDR`, `listen(16)`, and forks a child per connection.
  - The child reads until a blank line (at most 2047 bytes) and parses the method (8-byte buffer) and the path (up to 255 bytes, cut at `?`). Only `GET` and `HEAD` are accepted; a path that is empty or does not start with `/` gets 400, and one with a `..` component (`has_dotdot`; `a..b` is a name like any other) gets 403.
  - `/proc/...` is served straight from procfs; any other path is under the root (`-r`, default `/www`), and `/` means `/index.html`. `inside` resolves the file with `realpath` and refuses (403) one that ends up outside the root (`realpath` of `-r`, taken at start-up) or, for `/proc/...`, outside `/proc`: a symbolic link may point anywhere under the root, but not out of it.
  - Directories get an HTML listing, built in a 64 KiB buffer by `add`, which stops at the end of it. A file is streamed (`send_file`) in 64 KiB reads with its `fstat` size as `Content-Length`; a procfs file, whose size is 0, is read whole into a growing buffer first so its length is known. `HEAD` gets the same status and headers as `GET` (the real length) and no body, for files, listings and errors alike. Responses are HTTP/1.0 with `Connection: close`.
  - It logs one line per request on stdout (errors go to stderr), and the parent reaps children with `WNOHANG` after each `accept`.
- **`telnetd`**: port 23 (`-p`; `-l` another login program). For each connection a child (`setsid`, no terminal of its own) sends `DO TTYPE`, `DO NAWS`, `WILL ECHO`, `WILL SGA`, `DO SGA` and reads the answers: up to 0.5 s if the client says nothing (`nc`), up to 2 s for the terminal type after asking for it (`SB TTYPE SEND`). It then `forkpty`s `login -h ADDRESS` with `TERM` set to the client's type in lower case (`vt100` if none) and the client's size, and relays with `poll`: client bytes through a small state machine (CR LF and CR NUL → CR, `IAC IAC` → 255, IP/BRK → `^C`, EC → DEL, EL → `^U`, AYT → `[yes]`, `SB NAWS` → `TIOCSWINSZ` on the master; `WILL`/`DO` of other options refused), and the master's output with 255 doubled. When the master reads `EIO` (every slave file closed) or the client closes, it closes the master (the session is hung up), waits for the login and marks its utmp record dead (as rshd does). The accept loop reaps the relays.
- **`telnet [-e char] host [port]`**: line mode (cooked terminal, lines sent with CR LF) until the server says `WILL ECHO`, then character mode (raw terminal; Return as CR NUL). It answers `DO TTYPE` and `SB TTYPE SEND` with `$TERM`, `DO NAWS` with the size (again on `SIGWINCH`), `WILL SGA`/`WILL ECHO` with `DO`, and refuses the rest. The escape character (`^]` by default, which the console's monitor takes first, so tests use `-e ^X`) gives a `telnet>` prompt where `quit` ends it.
- **`sshd`**, **`ssh`**, **`ssh-keygen`**: see [SSH](#ssh-sshd-and-ssh-keygen) below.
- **`rshd`**: port 514 (`-p`). For each connection it forks; the child calls `setsid` (no controlling terminal, so `getpass` reads the socket), `dup2`s the socket onto fds 0-2, writes a greeting and runs `login -h ADDRESS`. A SIGCHLD handler (without `SA_RESTART`) interrupts `accept`, and each child reaped has its utmp record marked dead and appended to wtmp. There is no TTY, so `^C` does not reach remote commands. It logs each connection on stdout; errors go to stderr.
- **`echod`**: TCP and UDP on port 7 (`-p`). The parent `poll`s both sockets with a 1 s timeout, answers UDP datagrams itself, and forks a child per TCP connection that echoes until EOF. It logs each TCP connection and each datagram on stdout; errors go to stderr.
- **`nc`**: client (`nc [-u] [-v] host port`) or server (`nc -l [-u] [-k] [-v] port`).
  - `pump` polls the socket and stdin. At EOF on stdin it does `shutdown(SHUT_WR)` (TCP), or for UDP waits up to 1 s for replies.
  - For a UDP listener, replies go to the latest sender; stdin is not polled until the first datagram has arrived, so input typed before then waits (in the pipe or the terminal) and goes to that sender. Errors and the usage line go to stderr whether or not `-v` is given; unknown options are refused.
  - `-k` keeps accepting TCP connections, one at a time.
- **`ping`**: raw ICMP socket (root only). It sends echo requests whose payload starts with a send timestamp and computes RTT from that timestamp. One loop sends a request every interval, counted from the previous request (not from its reply), and `poll`s for replies until the next one is due. Replies must carry its id and a sequence number it has sent; a bitmap of answered sequence numbers counts a second reply as a duplicate (`(DUP!)`, `+N duplicates`), so "received" never exceeds "sent". Options as on Linux: `-c` count (none: until interrupted), `-i` interval in seconds (1, fractions allowed, at least 0.001), `-s` size (56, clamped to 8..1400), `-W` seconds to wait after the last of `-c` requests for the replies still due (1). Numbers are checked and unknown options rejected. SIGINT ends the loop and the statistics are printed. Errors go to stderr.
- **`ifconfig`**: `NET_IOC_GETIF` by index to list interfaces (addresses in host byte order in `struct netif_req`); `ifconfig IFACE` shows one; `ifconfig IFACE [ADDR] [netmask M] [gw G] [up|down]` looks the interface up by name, parses every word into a copy of the request (a bad address exits 1, a `netmask` or `gw` without an address 2, before anything is set), then issues `NET_IOC_SETIF` and lists the interfaces. Errors go to stderr.
- **`netstat`**: copies `/proc/net/{tcp,udp,dev,arp,stats}` to stdout: `-t` and `-u` the sockets (default both), only connected ones unless `-a` (all) or `-l` (only listening: TCP in `LISTEN`, datagram sockets with no remote address), as on Linux; `-i` interfaces, `-s` statistics, `-N` the ARP table, and `-r` a routing table built from `NET_IOC_GETIF` (each up interface's network, and the default route through the gateway). Unknown options are rejected (status 2).

### SSH: sshd, ssh and ssh-keygen

`user/bin/ssh/` builds one program, `/bin/ssh`, with `/bin/sshd` and `/bin/ssh-keygen` as links; `main.c` picks by `argv[0]`. It speaks SSH 2 (RFC 4251-4254) with one algorithm of each kind, OpenSSH's modern defaults, so the Mac's OpenSSH talks to it with no options:

| | Algorithm | Where |
|---|---|---|
| key exchange | `curve25519-sha256` (and `@libssh.org`), plus `kex-strict-s/c-v00@openssh.com` | `transport.c`: sequence numbers restart at 0 after each `NEWKEYS` (the Terrapin fix), and any unexpected message during the exchange is fatal |
| host key | `ssh-ed25519` | the server signs the exchange hash H; the client verifies it, then checks `known_hosts` |
| cipher | `chacha20-poly1305@openssh.com` | 64-byte keys: the second half encrypts the 4-byte length, the first half the payload (from block 1; block 0 is the Poly1305 key), the nonce is the sequence number |
| MAC, compression | `hmac-sha2-256` (listed, unused with an AEAD cipher), `none` | |

- **`buf.c`**: `struct buf` (a growing byte buffer with `buf_u32`, `buf_str`, `buf_mpint`), `struct rd` (bounds-checked readers that set `bad` instead of overrunning), base64, and key files in OpenSSH's formats: `openssh-key-v1` private keys (unencrypted: cipher and KDF `none`, two equal check words, the comment, padding 1, 2, 3...) and `ssh-ed25519 BASE64 comment` public lines. `key_load` checks that the public key matches the seed. Fingerprints are `SHA256:` and unpadded base64 of the key blob, as OpenSSH prints them.
- **`transport.c`**: the version lines (`SSH-2.0-Eunuchs_0.1`), `KEXINIT` (the two payloads are kept for H), the X25519 exchange, H = SHA-256 of V_C, V_S, I_C, I_S, the host key blob, Q_C, Q_S and K as an mpint; keys are SHA-256(K, H, letter, session id) extended by SHA-256(K, H, first part) to 64 bytes. `ssh_send` pads to a multiple of 8 (at least 4 bytes of random padding); `ssh_fill`/`ssh_next` decrypt the length, check the tag over the encrypted packet in constant time, and refuse packets over 35,000 bytes. There is no rekeying: a `KEXINIT` after the first ends the connection.
- **`sshd.c`**: loads (or makes) the host key, forks a child per connection (`setsid`), which runs the handshake and authentication: `publickey` (the blob must be listed in `~/.ssh/authorized_keys`; a request without a signature gets `PK_OK`; the signature covers the session id and the request) or `password` (`crypt` against `/etc/shadow`; empty and locked passwords never match; a failure sleeps a second; ten failures disconnect). Then one `session` channel: `pty-req` records the terminal type and size; `shell` with a pty runs `/bin/login -h ADDR -f USER` on a new pseudo-terminal (utmp, wtmp, motd); `exec`, or `shell` without a pty, forks, `initgroups`/`setgid`/`setuid`, sets a clean environment (`HOME USER LOGNAME SHELL PATH TERM SSH_CONNECTION`, `SSH_TTY` with a pty) and runs `SHELL -c CMD` with pipes for stdin, stdout and stderr (stderr returns as extended data type 1). The serving loop `poll`s the socket and the child's descriptors: client data is queued and written non-blocking (the window is re-opened by `WINDOW_ADJUST` as it drains); output is read only while the client's window has room. `window-change` is `TIOCSWINSZ`; `signal` is `kill`. When the child has exited and its output is drained (with a pty: when the master reads EIO, or a quiet 100 ms after the exit), it sends `exit-status` or `exit-signal`, `EOF` and `CLOSE`; then the pty session is hung up and its utmp record marked dead. Port forwarding, agent, X11 and global requests are refused.
- **`client.c`**: parses the OpenSSH-style command line, connects, runs the handshake, checks `~/.ssh/known_hosts` (keyed `host`, or `[host]:port` off port 22; `StrictHostKeyChecking` ask, accept-new, yes or no; a changed key is refused with the usual warning), authenticates with the identity (signing directly, without a `PK_OK` query) and then up to three passwords from `getpass`, opens the session (`pty-req` with `TERM` and `TIOCGWINSZ`, then `shell` or `exec`) and relays. In a pty session the terminal is raw (restored at exit, also by `atexit`), `SIGWINCH` becomes `window-change`, and `~.`, `~?` and `~~` are recognised at the start of a line. The exit status is the remote one, else 255.
- **`keygen.c`**: 32 bytes from `getrandom` become the seed; writes the private key at mode 0600 and the `.pub`; `-l` takes a private key, a public line or the first line of `known_hosts`/`authorized_keys`; `-y` prints the public line.

The cryptography is in libc (`crypto.h`; `user/lib/sha2.c`, `chacha.c`, `c25519.c`), tested on the host by `tests/host/test_crypto.c`. `c25519.c` follows TweetNaCl: field elements are 16 limbs of 16 bits in `int64_t`, with no `__int128` (tcc lacks it); the curve constants (d, 2d, sqrt(-1) and the base point) are computed at first use rather than written out. Random bytes come from `getrandom(2)`, fed by the kernel's generator ([07](07-devices-and-tty.md#random-numbers)).

## Concurrency and locking

User processes have one thread each, so the only concurrency inside a process is between the main flow and signal handlers. libc has no locks and none of it is async-signal-safe beyond the bare system call wrappers:

- **`errno` is one global int.** A handler that makes a failing system call overwrites the `errno` the interrupted code was about to read. Handlers should save and restore it.
- **stdio.** Every `FILE` operation in a handler can interleave with, or corrupt, the same stream's buffer in the main program (non-atomic copy-and-advance). `fprintf_fd`/`eprintf` are not safe either: they flush stdout first. Only `write(2)` (with a buffer formatted by `snprintf`) is safe from a handler.
- **Static state in libc**: `strtok`, `gmtime`, `localtime`, `asctime`, `ctime`, `tmpnam` (without a buffer) and `rand` keep static state; use the `_r` forms where they exist.
- **malloc** is not reentrant: the free list is modified without any protection. Never allocate in a handler.
- **Static result buffers**: `inet_ntoa`, `esh`'s `var_get` for computed specials (`RANDOM`, `SECONDS`, ...), and `ps.c`'s `field` return pointers to static storage.

Fork and exec interactions:

- The `fork` wrapper flushes every stream first (it calls the weak `__stdio_flush_all`, which is `fflush(NULL)` when stdio is linked), so buffered text is written once by the parent instead of being copied into the child and written twice. A raw `syscall(SYS_fork)` does not.
- `_exit` does not flush. Children that write with `printf` and then `_exit` lose unterminated output; `exit` would also run the parent's `atexit` handlers in the child.
- Descriptors are inherited unless `O_CLOEXEC`/`FD_CLOEXEC` is set (`stress` uses `pipe2(..., O_CLOEXEC)` and relies on `dup2` clearing the flag on the copy). `sh` closes its pipe ends explicitly in both parent and child.
- Ignored signals survive `exec`, while caught ones are reset by the kernel (`signal_exec`). That is why `child_exec` in the shell resets the five signals the interactive shell ignores or catches.
- Job control: the parent and the child both call `setpgid` so the process group exists before either side relies on it. The child also calls `tcsetpgrp` for foreground jobs, which works because `SIGTTOU` is ignored in the shell and only reset in the child after that call.

## Interfaces

### libc API by header

| Header | Contents |
|---|---|
| `unistd.h` | `__syscall`; `read write _exit fork execve execv execvp execl execlp execle pipe pipe2 fcntl getpid getppid brk sbrk sched_yield kill close lseek unlink rmdir link rename chdir getcwd dup dup2 sync fsync ftruncate setpgid getpgid getpgrp setsid getsid getuid geteuid getgid getegid setuid setgid chown access isatty sleep usleep sysconf gethostname ttyname symlink readlink truncate`, `getopt` with `optarg optind opterr optopt`; `STDIN_FILENO`..., `SEEK_*`, `R_OK`..., `_SC_PAGESIZE`, `_SC_CLK_TCK`; Eunuchs extras `sleep_ms(ms)` and `uptime_ms()`. |
| `stdio.h` | `FILE`, `stdin stdout stderr`; `fopen` (modes `r w a`, `+`, `b` ignored, `x` for `O_EXCL`, `e` for `O_CLOEXEC`) `fdopen freopen fclose fflush setvbuf setbuf fileno feof ferror clearerr`; `fgetc getc getchar ungetc fgets getline getdelim fread`; `fputc putc putchar fputs puts fwrite`; `fseek ftell rewind fgetpos fsetpos`; `printf fprintf dprintf sprintf asprintf` and their `v` forms, `snprintf`/`vsnprintf` (macros for `ksnprintf`/`kvsnprintf`); the `scanf` family; `perror remove rename tmpfile tmpnam`; `BUFSIZ` (4096), `EOF`, `_IOFBF _IOLBF _IONBF`; Eunuchs extras `fprintf_fd`, `eprintf(...)`, `fflush_stdout`. No `popen`. |
| `stdlib.h` | `malloc calloc realloc reallocarray free malloc_stats`; `exit _Exit abort atexit system`; `getenv setenv unsetenv putenv environ`; `atoi atol atoll atof strtol strtoul strtoll strtoull strtod strtof strtold`; `abs labs llabs div ldiv lldiv`; `qsort bsearch`; `rand srand random srandom`, `RAND_MAX`; `realpath mkstemp mkdtemp mktemp` (the templates need at least six trailing `X`s, and all of them are replaced); `getloadavg`; `EXIT_SUCCESS`, `EXIT_FAILURE`, `MB_CUR_MAX` (1). |
| `string.h` | everything in `kstring.h` (`memset memcpy memmove memcmp strlen strnlen strcmp strncmp strchr strrchr strstr strlcpy memchr_inv kstrtoul kisspace kisdigit kisprint`) plus `strcpy stpcpy strncpy strcat strncat strdup strndup strspn strcspn strpbrk strtok strtok_r strsep memchr memrchr strcasecmp strncasecmp strcoll strxfrm strerror`. |
| `errno.h` | `errno`, `strerror` (returns `char *`), all `E*` constants, `EWOULDBLOCK` and `ENOTSUP`. |
| `fcntl.h` | `open(path, flags, [mode])`, `creat`, `O_*`, `F_*`, `FD_CLOEXEC`, `AT_*`. |
| `sys/stat.h` | `stat fstat mkdir chmod fchmod umask utimensat futimens`, `struct stat` (POSIX `st_mtim`/`st_ctim` timespecs; `st_mtime`, `st_ctime` and `st_atime` are macros for the seconds), `UTIME_NOW`, `UTIME_OMIT`, `S_IS*`; `lstat` (a symbolic link itself). |
| `sys/statfs.h`, `sys/vfs.h`, `sys/statvfs.h` | `statfs fstatfs` (Linux's `struct statfs`, `*_SUPER_MAGIC`), `statvfs fstatvfs` (POSIX's `struct statvfs`, built from it). |
| `sys/mount.h` | `mount umount umount2`, `MS_RDONLY`, `MNT_FORCE`, `MNT_DETACH` (accepted, ignored). |
| `sys/resource.h`, `sys/times.h` | `getrusage` (`RUSAGE_SELF`, `RUSAGE_CHILDREN`, Linux's `struct rusage`), `times` (`struct tms`, ticks of 1/100 s). |
| `dirent.h` | `opendir readdir closedir`, fixed-size `struct dirent`, `DT_*`. |
| `sys/wait.h` | `wait waitpid wait3 wait4` (the last two fill a `struct rusage`), `WNOHANG WUNTRACED`, `WIFEXITED WEXITSTATUS WIFSIGNALED WTERMSIG WCOREDUMP WIFSTOPPED WSTOPSIG`. |
| `signal.h` | `sigaction signal sigprocmask sigsuspend pause raise strsignal`, inline `sigemptyset sigfillset sigaddset sigdelset sigismember`, `sigset_t` (32-bit), `sig_atomic_t` (`int`). |
| `termios.h` | `tcgetattr tcsetattr (TCSANOW/TCSADRAIN/TCSAFLUSH) cfmakeraw tcgetpgrp tcsetpgrp isatty ioctl`. |
| `time.h` | `time clock clock_gettime gettimeofday nanosleep sleep`, `gmtime gmtime_r localtime localtime_r timegm mktime difftime asctime asctime_r ctime ctime_r strftime tzset tzname timezone daylight`, `struct tm` (with `tm_isdst`, `tm_gmtoff`, `tm_zone`), `CLOCKS_PER_SEC`. Local time is UTC. |
| `sys/time.h` | `gettimeofday`, `struct timeval`, `struct timezone`. |
| `sys/types.h` | `ssize_t pid_t uid_t gid_t` (16-bit ids) `mode_t off_t ino_t dev_t nlink_t blksize_t blkcnt_t time_t` (64-bit) `suseconds_t clock_t`. |
| `stdint.h`, `inttypes.h` | Exact-, least- and fast-width integer types, `intptr_t`, `intmax_t`, their limits and `INTn_C` macros (LP64); `PRId64`-style format macros, `SCN*` for 32 and 64 bits, `strtoimax`/`strtoumax`. |
| `limits.h` | `CHAR_BIT`, the `char` (unsigned on RISC-V), `short`, `int`, `long`, `long long` limits, `SSIZE_MAX`, `PATH_MAX` (256), `NAME_MAX` (59), `PIPE_BUF`, `ARG_MAX`, `OPEN_MAX` (32), `MB_LEN_MAX`. |
| `ctype.h` | Inline ASCII `isalpha isdigit isalnum isxdigit islower isupper isspace isblank iscntrl isprint isgraph ispunct isascii tolower toupper toascii`. |
| `assert.h` | `assert(e)`, off with `NDEBUG`; may be included again after changing `NDEBUG`. |
| `math.h` | See [Mathematics](#mathematics-mathh). |
| `setjmp.h` | `jmp_buf sigjmp_buf setjmp longjmp _setjmp _longjmp sigsetjmp siglongjmp`. |
| `regex.h` | `regex_t regmatch_t regoff_t`, `regcomp regexec regerror regfree`, `REG_*` flags and errors. |
| `fnmatch.h` | `fnmatch(pattern, string, flags)`: `*`, `?`, `[...]` with ranges and `!`/`^`, `\` escapes; `FNM_NOESCAPE`, `FNM_PATHNAME`, `FNM_PERIOD`, `FNM_CASEFOLD`; returns 0 or `FNM_NOMATCH`. |
| `pwd.h`, `grp.h` | `struct passwd` (`pw_name pw_passwd pw_uid pw_gid pw_gecos pw_dir pw_shell`), `getpwnam getpwuid setpwent getpwent endpwent`; `struct group` (`gr_name gr_passwd gr_gid gr_mem`), `getgrnam getgrgid setgrent getgrent endgrent`. Lines and member lists may be of any length. The structures are static: the `*ent` functions and the lookups each have their own, and the lookups read the file through a stream of their own, so they do not disturb a `getpwent`/`getgrent` loop. |
| `curses.h` | The curses subset (see [curses](#curses-cursesh)); every supported call is listed in the header. |
| `sys/swap.h` | `swapon(volume, flags)`, `swapoff(volume)`: root only; the volume is `/dev/disk0p5`, `disk0p5` or its GPT name (`swap`). |
| `sys/reboot.h` | `reboot(how)`, `RB_AUTOBOOT`, `RB_POWER_OFF` (from `uapi/reboot.h`, Linux's values). |
| `sys/ptrace.h` | `ptrace(request, pid, addr, data)` and, from `uapi/ptrace.h`, the `PTRACE_*` requests, `struct user_regs`, `struct user_fpregs`, `struct ptrace_siginfo`, `struct ptrace_io`, `SI_USER`/`TRAP_*`/`SEGV_*` codes. As in glibc, `PTRACE_PEEKTEXT`/`PEEKDATA` return the word (set `errno` to 0 first to tell a word of -1 from an error); the kernel itself stores it at `*data`. See [14](14-debugger.md). |
| `sys/mman.h` | `mmap munmap mprotect msync mincore`, `PROT_*`, `MAP_SHARED`, `MAP_PRIVATE`, `MAP_FIXED`, `MAP_ANONYMOUS`, `MAP_FAILED`, `MS_ASYNC`, `MS_SYNC`, `MS_INVALIDATE`. |
| `poll.h` | `poll(fds, n, timeout_ms)`. |
| `sys/select.h` | `select`, `fd_set` (`FD_SETSIZE` 64), `FD_*` macros. |
| `sys/socket.h` | `socket bind listen accept accept4 connect getsockname getpeername send recv sendto recvfrom setsockopt getsockopt shutdown`, `MSG_NOSIGNAL` (defined here, but not in `uapi/net.h`'s list). |
| `netinet/in.h` | `htons ntohs htonl ntohl` (inline), `TCP_NODELAY`. |
| `arpa/inet.h` | `inet_aton inet_addr inet_ntoa`, `INADDR_NONE`. |
| `netdb.h` | `resolve_host(name, &addr)` (returns 0 or -1; no DNS). |
| `eunuchs.h` | `dbg_mark dbg_break dbg_strace dbg_ps dbg_files dbg_fscrash dbg_vm dbg_profile`, all `SYS_debug` (502) operations. |

### Command reference

Standalone programs (each `user/bin/NAME.c` → `/bin/NAME`):

| Name | Usage | Notes |
|---|---|---|
| `init` | `init [-s]`, `init [-1] PROG [ARGS...]`, `init s\|0\|6` | pid 1: single-user (a root shell) or multi-user (`/etc/rc`, then `login` on the console). PROG: run that instead; `-1`: once. SIGTERM: single-user; SIGUSR1/SIGUSR2: reboot/power off. As a command: signal pid 1 (see [init](#init)). |
| `shutdown` | `shutdown [-r\|-h\|-p\|-P] [-k] [TIME] [MESSAGE...]`, `shutdown -c [MESSAGE...]` | Root only. `-r` reboot, `-h`/`-p`/`-P` power off (the default; there is no halted state), `-k` only warn, `-c` cancel the pending shutdown. TIME: `now` (the default), `+MINUTES` or `HH:MM` (tomorrow if past). A delayed shutdown (`-k` too) runs in the background in a session of its own, with its pid in `/tmp/shutdown.pid`, written by the parent before it returns (one is pending only if that pid is a running `shutdown`, so the file left by a reboot is ignored); a second one is refused. The child waits on a pipe for the parent's message to be out before its first warning. Warnings (`*** System shutdown message from root ***`, the time left and MESSAGE) go to `/dev/console` when it starts, at 60, 30, 15, 10, 5, 2 and 1 minutes and 30 and 10 seconds before, and at the time. Then it syncs and signals init (SIGUSR1 reboot, SIGUSR2 power off). |
| `esh` (also `sh`) | `esh`, `esh -c CMDS [NAME ARGS]`, `esh FILE [ARGS]`, `esh -i`, `esh -l` | The shell; see [12-shell.md](12-shell.md). |
| `ls` | `ls [OPTION]... [FILE]...` | GNU-style; see [The `ls` command](#the-ls-command). |
| `cat` | `cat [FILE...]` | stdin with no arguments; 4 KiB reads. |
| `grep` | `grep [-EFGcHhilnoqsvwx] [-e PATTERN]... [PATTERN] [FILE...]` | libc regular expressions: basic (`-G`), extended (`-E`) or fixed strings (`-F`); several `-e` patterns, or the lines of one, are alternatives. Lines of any length, read through stdio. Exit status as GNU: 0 if any match, 1 if none, 2 for a usage error or a file that could not be read (even if others matched), but 0 with `-q` once a line matches. `-s` silences messages about unreadable files. |
| `ps` | `ps [options]` | procps-style: dashed options are System V (`-ef`, `-lf`, `-ejH`, `-o pid,args`), undashed are BSD (`aux`, `axjf`), and they mix. See [The `ps` command](#the-ps-command). |
| `more`, `less` | `more [-NiRsFEd] [-NUM] [+NUM \| +/PAT] [FILE...]` | Pager; see [The `more` and `less` pager](#the-more-and-less-pager). |
| `man`, `apropos`, `whatis` | `man [-a] [-w] [SECTION] NAME...`, `man -l FILE...`, `man -k REGEX...`, `man -f NAME...` | The manual; see [The manual](#the-manual-man-apropos-whatis). |
| `vi`, `view` | `vi [-R] [+N \| + \| +/PAT] [FILE...]` | The editor's vi personality; `view` is read-only. See [The editor](#the-editor-vi-and-emacs). |
| `emacs`, `em`, `edit` | `emacs [+N] [FILE...]` | The same program's emacs personality. |
| `tcc` | `tcc [-c] [-o OUT] [-I DIR] [-D X] [-L DIR] [-l LIB] FILE...`, `tcc -run FILE.c [ARGS]` | TinyCC: compiles, assembles and links C for Eunuchs; see [13](13-toolchain.md). |
| `db` | `db PROG [ARGS]`, `db --args PROG ARGS...`, `db -p PID [PROG]`, with `-ex CMD` and `-batch` | gdb-like source-level debugger on `ptrace`; see [14](14-debugger.md). |
| `kinstall` | `kinstall`, `kinstall [-r] KERNEL`, `kinstall --rollback` | Root only (`kinstall: must be root`), except to show the two kernel slots (and any `.new` copy left by a crash). Installs `KERNEL` as `/boot/kernel.elf` after moving the current one to `/boot.old/kernel.elf` (each copy written as `.new`, `fsync`ed, renamed; nothing if it is already installed; `-r` then reboots through init, like `reboot`); or swaps the slots (`--rollback`: both `.new` copies are written and synced, then `/boot`'s renamed first, so a crash never loses either kernel; with an empty `/boot`, it moves the old kernel there). Refuses a file that is not a Eunuchs kernel, in `/boot.old` for a rollback too. On a bare image the slots are `/boot/kernel.elf` and `/boot/kernel.old.elf`. See [01](01-boot-and-platform.md#0-the-boot-loader-bootebootc). |
| `make` | `make [-f FILE] [-C DIR] [-nsikBpqd] [VAR=value] [TARGET...]` | POSIX-style make with GNU functions and built-in rules for tcc; see [13](13-toolchain.md#binmake-userbinmakec). |
| `top` | `top [-d SECONDS] [-o cpu\|mem\|swap\|time\|pid] [-b] [-n FRAMES]` | Full-screen process and memory monitor (curses); `-b` prints plain-text frames without a terminal. See [The memory tools](#the-memory-tools-top-vmstat-free-pmap-fincore-dropcache-swapon). |
| `vmstat` | `vmstat [-w] [DELAY [COUNT]]`, `vmstat -s` | Paging and CPU activity per interval; `-s` lists every `/proc/vmstat` counter with its meaning. |
| `free` | `free [-k\|-m\|-g\|-h] [-w] [-s SECONDS [-c COUNT]]` | Memory and swap totals (its own program now, no longer an eutils applet). |
| `pmap` | `pmap [-q] PID...` | A process's mappings from `/proc/PID/maps`, with RSS, swap and dirty sizes. |
| `fincore` | `fincore [-v] FILE...` | How much of each file is in the page cache (`mincore`); `-v` draws a strip. |
| `dropcache` | `dropcache` | Root: write `/proc/drop_caches` and report what was dropped. |
| `fault` | `fault [off] \| [-k PCT] [-p PCT] [-b PCT] [-w PCT] [-a] [COMMAND...]` | Root: fault injection through `/proc/fault`; with a command, marks itself and runs it so the command's kmallocs, page allocations, disk I/O or disk writes only (`-w`) fail at random. |
| `swapon`, `swapoff` | `swapon [VOLUME\|-a]`, `swapoff [VOLUME]` | Show, enable or disable swap (root); `swapoff` is a hard link to `swapon`. |
| `ping` | `ping [-c N] [-i SECONDS] [-s SIZE] [-W SECONDS] HOST` | Raw ICMP, root only. Until interrupted without `-c`. |
| `nc` | `nc [-uv] HOST PORT`, `nc -l [-ukv] PORT` | TCP or UDP netcat. |
| `ifconfig` | `ifconfig [IFACE]`, `ifconfig IFACE [ADDR] [netmask M] [gw G] [up\|down]` | Configuring needs root. |
| `netstat` | `netstat [-tual] [-i] [-r] [-s] [-N]` | Prints `/proc/net/*`: sockets (`-a` all, `-l` listening), interfaces, routes, statistics, ARP. |
| `httpd` | `httpd [-p PORT] [-r ROOT]` | Default 80 and `/www`; serves `/proc/...` live. `make run` forwards Mac port 8080. |
| `telnetd` | `telnetd [-p PORT] [-l LOGIN]` | Default 23; `login` on a pseudo-terminal per connection, with the client's terminal type and size. `make run` forwards Mac port 2323. |
| `telnet` | `telnet [-e CHAR] HOST [PORT]` | Telnet client: line mode until the server echoes, then raw; sends `TERM` and the window size. |
| `sshd` | `sshd [-p PORT] [-h HOSTKEY]` | Default 22; public-key and password logins, a login on a pseudo-terminal or a command. Makes `/etc/ssh/ssh_host_ed25519_key` if missing. `make run` forwards Mac port 2222. |
| `ssh` | `ssh [-tTq] [-p PORT] [-l USER] [-i KEY] [-o OPT] [USER@]HOST [CMD...]` | SSH client: `known_hosts`, key then password, raw terminal with `~.` and window-size changes. |
| `ssh-keygen` | `ssh-keygen [-q] [-f FILE] [-N ""] [-C COMMENT]`, `-l`, `-y` | Ed25519 keys in OpenSSH's formats; fingerprints. |
| `rshd` | `rshd [-p PORT]` | Default 514; `login` per connection with the socket as its terminal (none). |
| `echod` | `echod [-p PORT]` | TCP and UDP echo, default 7. `make run` forwards Mac UDP port 5555. |
| `utests` | `utests [MODE]` | 49 user-space tests ending in `UTEST RESULT: PASS\|FAIL`. Modes `persist-check`, `crash-commit-write\|check`, `crash-log-write\|check` and `stress[:secs]` are used by `tools/run_tests.py`. |
| `stress` | `stress [-j WORKERS] [-t SECS] [-n ITERS] [-v]` | Defaults: 8 workers, 10 s. Each iteration: an `echo \| cat` pipeline, file I/O in `/tmp`, a COW fork with `mmap`, and 16 KiB over loopback TCP. Prints `STRESS RESULT: PASS\|FAIL`. |
| `segv` | `segv [null\|text\|stack\|illegal\|kernel]` | Crashes on purpose to show the kernel's fault report. |
| `spin` | `spin [MS]` | Busy loop in user mode (default 2000 ms). |
| `memhog` | `memhog [-q] [-h SECONDS] MB` | Fills MB MiB of anonymous memory with a pattern derived from each word's address and checks it; forks; the child checks again and rewrites a quarter of the pages; the parent re-checks its own; prints the paging counters that changed (`-q`: less output; `-h SECONDS` holds after filling, before checking, so another program can watch or `swapoff` meanwhile). Exit 0 if every word was right. A test of swap. |
| `exitcode` | `exitcode N [check-args A B]`, `exitcode fdopen FD`, `exitcode env NAME VALUE` | Test helper used by `utests`. |
| `hello` | `hello [ARGS...]` | Prints its pid, parent and arguments. |
| `eutils` | (through the links below) | Multi-call binary. |

`eutils` applets (hard links in `/bin`, list from `EUTILS_LINKS`):

| Name | Usage | Notes |
|---|---|---|
| `echo` | `echo [ARG...]` | No options; no escape processing. |
| `mkdir` | `mkdir [-p] DIR...` | Mode 0755. `-p` (only as the first argument) creates missing parents and accepts an existing directory (`mkdir_p`). Before, `mkdir -p` made a directory named `-p`, which is how the `/usr/src` Makefile's `mkdir -p $(BIN)` left a `-p` behind. |
| `rm` | `rm [-rf] FILE...` | `-r` (or `-R`) removes directories and their contents depth first (`rm_tree`, using `lstat`: a symbolic link is removed, never what it points to); `-f` ignores missing files; options may be combined (`-rf`, `-fr`) and `--` ends them. Names in a directory are read before any is removed, so the walk does not depend on how the filesystem reorders a directory as it shrinks. There is no `-i`; `rm -r /` is refused. |
| `rmdir` | `rmdir DIR...` | |
| `touch` | `touch [-c] FILE...` | Sets the modification time to now (`utimensat`); creates a missing file (0644) unless `-c`. |
| `ln` | `ln [-sfn] TARGET LINK`, `ln [-sfn] TARGET... DIR` | Hard links, or symbolic ones with `-s` (the target is stored as given). `-f` removes an existing LINK first; into a directory (a link to one counts unless `-n`) each gets its own name. |
| `mv` | `mv [-f] SOURCE DEST`, `mv [-f] SOURCE... DIR` | `rename`; into `DIR/<basename>` when the last argument is a directory (required with several sources). Across filesystems (`EXDEV`) it copies with `copy_tree` (symbolic links as links) and then removes the source with `rm_tree`. `-f` is accepted and does nothing (`mv` never asks). |
| `cp` | `cp [-r] SOURCE... DEST` | With several sources, or when `DEST` is a directory, each source goes to `DEST/<basename>`. Directories need `-r` (`copy_tree`, which reads a directory's names before copying, as `rm_tree` does). A new file gets the source's permission bits less the umask, so a copied program stays executable; an existing file keeps its mode. `--` ends options; an unknown option is a usage error (2). It refuses to copy a file onto itself (same `st_dev` and `st_ino`: `cp: A and B are the same file`, exit 1, the file untouched), including `cp f dir` when `dir/f` is `f`. `copy_tree` reads the source's names before creating the target, skips an entry that is the target itself and refuses a target that is the source directory, so `cp -r dir dir/sub` copies once. Trailing slashes are ignored when naming the copy (`cp -r src/ destdir` makes `destdir/src`, as GNU cp does). Out of memory gives `ENOMEM`. |
| `wc` | `wc [-clmw] [FILE...]` | Counts in the order lines, words, characters (`-m`: UTF-8, every byte but continuation bytes), bytes; the file name after the counts and a `total` line for several files, as GNU (the columns are always 7 wide). Words are split on space, `\t`, `\n`, `\v`, `\f` and `\r`. An unknown option is a usage error. |
| `stat` | `stat PATH...` | Inode, type, size, blocks, links, mode. |
| `head` | `head [-n N \| -N] [FILE]` | Default 10 lines; reads a byte at a time. `-n5` works too; a count that is not a number is an error. |
| `tail` | `tail [-n N \| -n +N \| -N] [FILE]` | Reads the whole input into memory. `-n 0` prints nothing; `-n +N` prints from line N on. |
| `tee` | `tee [FILE]` | One file at most. |
| `chmod` | `chmod [-R] MODE FILE...` | Octal (at most 07777) or symbolic: comma-separated clauses `[ugoa]*` then one or more `[-+=]` with `[rwxXst]*` or one of `u g o` (`apply_mode`). With no `ugoa`, bits set in the umask are left alone (POSIX). An invalid mode changes nothing (exit 1). `-R` (`walk`) recurses, leaving symbolic links inside the tree alone. |
| `chown` | `chown [-R] USER[:[GROUP]] FILE...`, `chown [-R] :GROUP FILE...` | Names through `getpwnam`/`getgrnam`, or numbers; `USER:` sets the user's login group. `-R` as `chmod`'s (no `lchown`, so symbolic links inside the tree are skipped). |
| `env` | `env [-i] [-u NAME]... [NAME=VALUE...] [CMD ARGS...]` | Prints the environment, or runs a command with changes. `-i` (or `-`) starts from an empty environment. Exit 127 if the command is not found, 126 if it cannot be run, 125 for an unknown option. |
| `id` | `id [-u \| -g \| -G] [-n] [-r] [USER]` | GNU format: `uid=N(name) gid=N(name)`, then `euid=`/`egid=` only when they differ, then `groups=`. Names from `getpwuid`/`getgrgid`. The kernel has no supplementary groups: the groups are the effective gid followed by the `/etc/group` entries that list the effective user. |
| `crc32` | `crc32 [FILE...]` | zlib CRC-32 and length (stdin without arguments). |
| `profile` | `profile start [HZ] \| stop \| clear \| report \| dump [HOSTPATH] \| run CMD...` | Kernel sampling profiler through `dbg_profile` (root only, except `report`); `report` prints `/proc/profile`; `dump` needs semihosting (default `build/profile.bin`). `run` exits with the command's status; a command that cannot be run is reported through a close-on-exec pipe (127 or 126, no report). Usage goes to stderr. |
| `true`, `false` | | Exit 0 and 1. |
| `yes` | `yes [STRING...]` | The arguments joined by spaces, several lines per `write`, until a write fails (exit 1: with `SIGPIPE` ignored, `EPIPE` ends it). |
| `kill` | `kill [-SIG\|-N\|-s SIG] [--] PID...`, `kill -l [SIG...]` | Negative pid = process group. Names (any case, with or without `SIG`) come from the `SIGNALS` X-macro in `uapi/signal.h`, so every signal the kernel has is known. `-l N` prints a name (an exit status 128+N too), `-l NAME` a number. Job specs need the shell's `kill`. |
| `date` | `date` | UTC from `CLOCK_REALTIME` via `gmtime_r`. |
| `dmesg` | `dmesg` | Copies `/dev/kmsg`. |
| `sleep` | `sleep SECS[.FRACTION]` | Millisecond resolution (three fraction digits). |
| `strace` | `strace CMD [ARGS...]` | `dbg_strace(1)` then `execvp`; the trace goes to the kernel log/console. |
| `dbg` | `dbg break \| mark TEXT \| vm \| files \| ps \| fscrash POINT` | Front end for `SYS_debug`. `break` and `fscrash` are for root. |
| `uname` | `uname` | Prints `Eunuchs 0.1 riscv64`. |
| `clear` | `clear` | ANSI home + clear screen. |
| `reboot`, `poweroff`, `halt` | `reboot [-f]`, `poweroff [-f]`, `halt [-f]` | Root only. Like `shutdown -r now` and `shutdown -p now` (`halt` powers off), without the warning: sync, signal init (SIGUSR1 or SIGUSR2), and wait for init's signals to end it. init terminates every process and calls `reboot(RB_AUTOBOOT)` (restart through the boot loader) or `reboot(RB_POWER_OFF)`. `-f` calls `reboot(2)` at once, without init: the kernel syncs every filesystem first, so every write that has returned survives, but no process is told. To install a kernel: `kinstall -r NEW`. |

`textutils` applets (`TEXTUTILS_LINKS`):

| Name | Usage | Notes |
|---|---|---|
| `sort` | `sort [-nrufbc] [-t SEP] [-k F[.C][,F[.C]][nrfb]]... [-o FILE] [FILE...]` | Up to 8 keys; `-c` checks the order; `-o` may name an input file. |
| `uniq` | `uniq [-cdui] [-f N] [-s N] [INPUT [OUTPUT]]` | Adjacent duplicates; `-f` skips fields, `-s` characters; `-d -u` together write nothing. |
| `cut` | `cut -b LIST \| -c LIST \| -f LIST [-d C] [-s] [FILE...]` | LIST: `N`, `N-M`, `N-`, `-M`, comma separated. `-c` counts bytes. |
| `tr` | `tr [-cds] SET1 [SET2]` | Ranges, `[:alpha:]`-style classes, `[c*n]`, escapes. |
| `nl` | `nl [-b a\|t\|n] [-n ln\|rn\|rz] [-w N] [-s SEP] [-v N] [-i N] [FILE]` | Numbers non-empty lines by default. |
| `tac`, `rev` | `tac [FILE...]`, `rev [FILE...]` | Lines in reverse order; characters of each line reversed. |
| `paste` | `paste [-s] [-d LIST] FILE...` | |
| `comm` | `comm [-123] FILE1 FILE2` | Sorted inputs. |
| `cmp` | `cmp [-l \| -s] FILE1 FILE2 [SKIP1 [SKIP2]]` | Exit 0 same, 1 different, 2 trouble. |
| `fold` | `fold [-bs] [-w WIDTH] [FILE...]` | Default width 80. |
| `expand` | `expand [-i] [-t N \| -t LIST] [FILE...]` | |
| `od` | `od [-A o\|d\|x\|n] [-t TYPE]... [-bcdox] [-j SKIP] [-N COUNT] [-v] [FILE...]` | TYPE: `o x d u` with size `1 2 4 8` (or `C S I L`), `c`, `a`. Default `-t o2`. |
| `xxd` | `xxd [-b \| -p \| -i \| -r] [-u] [-c COLS] [-g BYTES] [-l LEN] [-s SEEK] [IN [OUT]]` | Hex dump, binary digits (`-b`), plain (`-p`), C array (`-i`), or back to binary (`-r`, patching `OUT` in place). |
| `strings` | `strings [-a] [-n MIN] [-t d\|o\|x] [FILE...]` | Printable runs of at least 4 (the whole file is always scanned). |
| `cksum` | `cksum [FILE...]` | `CRC SIZE NAME`. |
| `md5sum`, `sha256sum` | `md5sum [-c] [FILE...]`, `sha256sum [-c] [FILE...]` | `-c` checks `HASH  NAME` lines. |

Standalone:

| Name | Usage | Notes |
|---|---|---|
| `sed` | `sed [-nEsuz] [-i[SUFFIX]] [-e SCRIPT]... [-f FILE]... [SCRIPT] [FILE...]` | Addresses `N`, `$`, `/RE/[I]`, `\cREc`, `FIRST~STEP`, `A,B`, `A,+N`, `A,~N`, `0,/RE/`, `!`. Commands `{ } = a i c b t T : d D e F g G h H l n N p P q Q r v w s y z #`. `s` flags `g p N i e w FILE`. `--quiet`, `--regexp-extended`, `--separate`, `--in-place[=SUFFIX]`. |
| `find` | `find [PATH...] [EXPRESSION]` | Tests `-name -iname -path -ipath -type -size -mtime -mmin -ctime -cmin -atime -amin -newer -perm -user -group -uid -gid -nouser -nogroup -links -inum -empty -readable -writable -executable -true -false`; actions `-print -print0 -printf -ls -exec ... ; -exec ... {} + -ok -delete -prune -quit`; options `-maxdepth -mindepth -depth -xdev`. `-printf` knows `%p %f %h %s %d %m %M %u %U %g %G %i %n %y %t %T?`. |
| `xargs` | `xargs [-0] [-d DELIM] [-n MAX] [-L LINES] [-l[N]] [-I STR] [-i[STR]] [-s SIZE] [-P N] [-rtpx] [COMMAND [ARG...]]` | `-E`/`-e` are accepted and ignored. |


Standalone (Tier 2):

| Name | Usage | Notes |
|---|---|---|
| `awk` | `awk [-F FS] [-v VAR=VALUE]... 'PROGRAM' \| -f PROGFILE... [FILE \| VAR=VALUE]...` | POSIX awk plus `fflush`, `nextfile`, `delete ARRAY`, `length(ARRAY)`, `**`, `func`, `ENVIRON`, `-F t` for a tab. RS is one character, `""` (paragraphs) or a longer regex; `RT`. |
| `bc` | `bc [-lqsw] [FILE...]` | POSIX bc plus `else` (newlines allowed before it), `print`, `halt`, `read()`, `continue`, `!`, `&&`, `\|\|`, `last`/`.`, comments with `#`, multi-letter names. `-l`: `s c a l e j` and `scale=20`. |
| `diff` | `diff [-u \| -U N \| -c \| -C N] [-qrNibwBa] [--label NAME]... FILE1 FILE2` | Exit 0 same, 1 different, 2 trouble. |
| `tar` | `tar -c\|-x\|-t [-zvkmpOh] [-f ARCHIVE] [-C DIR] [--exclude PATTERN] [FILE\|MEMBER...]` | The bundle may come without a dash (`tar czf a.tgz dir`). |
| `gzip`, `gunzip`, `zcat` | `gzip [-cdfklNnqtv19] [FILE...]`, `gunzip [-cfklNnqtv] [FILE...]`, `zcat [FILE...]` | `FILE` becomes `FILE.gz` (mode and time kept) unless `-c` or `-k`; `-l` lists, `-t` tests. Refuses to write compressed data to a terminal without `-f`. |

`fileutils` applets (`FILEUTILS_LINKS`):

| Name | Usage | Notes |
|---|---|---|
| `du` | `du [-ahsbck] [-d DEPTH] [FILE...]` | KiB by default. |
| `dd` | `dd [if=F] [of=F] [bs=N] [ibs=N] [obs=N] [count=N] [skip=N] [seek=N] [conv=notrunc,noerror,sync,ucase,lcase,fsync] [status=none\|noxfer]` | Sizes take `c w b k K M G` and `x`. |
| `basename`, `dirname` | `basename NAME [SUFFIX]`, `basename -a [-s SUFFIX] NAME...`, `dirname NAME...` | |
| `realpath` | `realpath [-e \| -m] [-q] PATH...` | Symbolic links resolved. |
| `readlink` | `readlink [-f \| -e \| -m] [-n] FILE...` | A link's target; `-f -e -m` the canonical path, as `realpath`. |
| `truncate` | `truncate [-c] -s [+-<>/%]SIZE[KMGT] \| -r REFFILE FILE...` | |
| `df` | `df [-ahikT] [FILE...]` | |
| `mount`, `umount` | `mount`, `mount [-rw] [-t TYPE] [-o ro\|rw] SOURCE DIR`, `mount -o remount,ro\|rw DIR`, `umount DIR\|SOURCE...` | Root only. Types `efs` (SOURCE: `disk0p4` or a label such as `home`), `proc`, `devfs`, `9p` (SOURCE: the tag). The listing shows `rw`, `ro`, or `ro,errors` for a filesystem a disk write error made read-only; `remount,rw` undoes that. |
| `mktemp` | `mktemp [-dqtu] [-p DIR] [TEMPLATE]` | Default `$TMPDIR/tmp.XXXXXXXXXX` (`/tmp`). At least 3 `X`s. |
| `chgrp` | `chgrp [-R] GROUP FILE...` | Root only (the kernel's `chown` rule). |
| `file` | `file FILE...` | |
| `sync` | `sync [FILE...]` | With files, `fsync` each (and report lost writes: `sync: error syncing 'F': ...`). |
| `seq` | `seq [-w] [-s SEP] [-f FORMAT] [FIRST [INCREMENT]] LAST` | Decimals as many as FIRST or INCREMENT have. |
| `expr` | `expr EXPRESSION` | `\| & = == != < <= > >= + - * / % :`, `match substr index length`, `+ TOKEN`, `( )`. |
| `test`, `[` | `test EXPRESSION`, `[ EXPRESSION ]` | The shell's builtins usually run instead; these are for `find -exec`, `xargs` and other programs. `-h`/`-L`: a symbolic link (`lstat`). |
| `printf` | `printf FORMAT [ARGUMENT...]` | `%d %i %o %u %x %X %f %e %g %a %c %s %b %%`, flags, `*` widths; escapes `\a \b \c \e \f \n \r \t \v \NNN \xHH`. |

`sysutils` applets (`SYSUTILS_LINKS`):

| Name | Usage | Notes |
|---|---|---|
| `timeout` | `timeout [-s SIGNAL] [-k DURATION] [--preserve-status] DURATION COMMAND [ARG...]` | DURATION: seconds with `s m h d`; 0 means none. Exit 124 on timeout. |
| `nohup` | `nohup COMMAND [ARG...]` | Ignores SIGHUP; output to `nohup.out` (or `$HOME/nohup.out`) when standard output is a terminal. |
| `time` | `time [-p \| -v] COMMAND [ARG...]` | `real`, `user` and `sys` on stderr. |
| `whoami`, `groups` | `whoami`, `groups [USER...]` | Groups from `/etc/group` (what `login` and `su` give the kernel). |
| `hostname` | `hostname [-s] [NAME]` | Setting it writes `/etc/hostname`. |
| `tty` | `tty [-s]` | |
| `printenv` | `printenv [NAME...]` | |
| `uptime` | `uptime [-p \| -s]` | ` 05:13:20 up 3 min,  1 user,  load average: 0.44, 0.10, 0.03` |
| `cal` | `cal [-y] [[MONTH] YEAR]` | Gregorian throughout (no 1752 gap). |
| `pgrep`, `pkill` | `pgrep [-flaxinovc] [-d DELIM] [-u USER] [-P PPID] PATTERN`, `pkill [-SIGNAL \| -s SIGNAL] [-flxinovce] [-u USER] [-P PPID] PATTERN` | |
| `pidof` | `pidof [-s] [-o PID] NAME...` | Newest first. |
| `killall` | `killall [-q] [-v] [-SIGNAL \| -s SIGNAL] NAME...`, `killall -l` | |
| `watch` | `watch [-t] [-g] [-n SECS] [-c COUNT] COMMAND [ARG...]` | Interval at least 0.1 s; ^C stops it. |

### Files in the disk image

`FS_FILES` in the Makefile, installed in order into the image's `root` partition by `build/tools/eudisk install` (partition size `FS_MB` = 64 MiB). The image is one GPT disk: `boot` and `boot.old` (16 MiB each, `kernel.elf` in each, mounted on `/boot` and `/boot.old`), `root` and `home` (64 MiB, `/guest` owned by 1000:1000), and `swap` (128 MiB of swap space):

| Path | Source |
|---|---|
| `/bin/<prog>` for every `user/bin/*.c` and every directory `user/bin/<prog>/` (so also `/bin/db`, `/bin/edit`, `/bin/esh`, `/bin/make`), and `/bin/tcc` | `build/user/stripped/<prog>` (DWARF stripped, symbols kept) |
| `/bin/sh` | hard link to `/bin/esh` |
| `/bin/less` | hard link to `/bin/more` |
| `/bin/gunzip`, `/bin/zcat` | hard links to `/bin/gzip` |
| `/bin/swapoff` | hard link to `/bin/swapon` |
| `/bin/vi`, `/bin/view`, `/bin/emacs`, `/bin/em` | hard links to `/bin/edit` |
| `/bin/cc` | hard link to `/bin/tcc` |
| `/mnt/`, `/mnt/host/` | empty; the Mac's shared directory is mounted on `/mnt/host` under `make run` ([06](06-filesystems.md#9pfs-host-directories)) |
| `/usr/include/` | `user/include/` and `lib/include/` (the headers tcc compiles against) |
| `/usr/lib/crt1.o`, `crti.o`, `crtn.o`, `libc.a` | the start-up files and the libc as an archive, from `build/sysroot` |
| `/usr/lib/tcc/` | `libtcc1.a`, `runmain.o` and tcc's own headers |
| `/usr/src/` | the sources of every program (`user/bin/`) and `user/usr-src/Makefile` |
| `/usr/src/eunuchs/` | the whole source tree needed to rebuild the system (kernel, libc, programs, tcc, kld, build scripts): `cd /usr/src/eunuchs && sh tools/selfhost.sh` ([13](13-toolchain.md#the-source-tree-in-the-image-usrsrceunuchs)) |
| `/bin/<applet>` for every `EUTILS_LINKS` name | hard link to `/bin/eutils` (`=@/bin/eutils`) |
| `/bin/<applet>` for every `TEXTUTILS_LINKS`, `FILEUTILS_LINKS` and `SYSUTILS_LINKS` name | hard links to `/bin/textutils`, `/bin/fileutils` and `/bin/sysutils` (`MULTI_LINKS`) |
| `/etc/motd`, `/etc/passwd`, `/etc/group`, `/etc/hostname`, `/etc/eshrc`, `/etc/shadow` (0600), `/etc/rc`, `/etc/rc.conf`, `/etc/rc.shutdown` | `user/etc/`; marked `+` (configuration: if you edit one in `disk.img`, an update leaves yours and writes the new version as `FILE.new`) |
| `/dev/`, `/proc/` | empty mount points |
| `/tmp/` | mode 0777 |
| `/var/`, `/var/run/`, `/var/log/` | utmp, wtmp, and the daemons' logs |
| `/bin/<applet>` for every `LOGIN_LINKS` name | hard links to `/bin/login` (mode 4755) |
| `/www/`, `/www/index.html` | `user/www/index.html` |
| `/usr/share/man/manN/` | `man/manN/*` (`MAN_PAGES`) |
| `/bin/apropos`, `/bin/whatis` | hard links to `/bin/man` |
| `/home/`, `/home/guest/` | mount point, and the directory used when no home partition is mounted |
| `/boot/`, `/boot.old/` | mount points for the boot partitions |

`build/fs.img` (the tests' image) is made afresh whenever anything in it changes. `disk.img` (what `make run` uses) is made once and then updated in place: unchanged system files are replaced (hard links survive), files you modified are backed up to `/var/backup/DATE-TIME/` first, edited configuration files stay, and a record of what was installed is kept in `/var/lib/eudisk/manifest` ([11](11-build-and-testing.md)). So what you create there survives `make`.

`/etc/passwd` has the standard seven fields (`chown`, `id` and the accounts programs use libc's `getpwnam`/`getpwuid`); `esh` reads it for user names, home directories and `~user`:

```
root:x:0:0:root:/:/bin/esh
guest:x:1000:1000:guest:/home/guest:/bin/esh
```

### Adding a program or an applet

**A new program:**
1. Create `user/bin/foo.c` with `int main(int argc, char **argv)`. Include only headers from `user/include` (and `uapi/`).
2. Run `make`. The wildcard in `UPROGS` builds `build/user/bin/foo`, strips it, and `FS_FILES` puts it at `/bin/foo`.
3. Keep stacks small (8 MiB total), and flush stdio before `fork` or `_exit`. Floating point is fine.
4. Write its manual page, `man/man1/foo.1` (or section 8 for administration), following `man/README.md`; `make test-host` fails while a program in `/bin` has no page.

**A new eutils applet:**
1. Add a `if (!strcmp(prog, "foo")) { ... }` branch in `eutils.c` `main`, before the final `else` chain, or as a helper function like `head`/`tail`.
2. Add `foo` to `EUTILS_LINKS` in the Makefile.
3. Update the comment at the top of `eutils.c` and the tables here.

The other multi-call binaries work the same way: a `foo_main(argc, argv)` in `textutils.c`, `fileutils.c` or `sysutils.c`, a line in its `main`, and the name in `TEXTUTILS_LINKS`, `FILEUTILS_LINKS` or `SYSUTILS_LINKS`.

**A new libc function or system call wrapper:** add the code to the file for its area (`libc.c` for system call wrappers, `net.c` for networking, `stdio.c`, `stdlib.c`, `strings.c`, `math.c`, `time.c`, `unistd2.c`, ...; a new file in `user/lib/` is picked up by the `ULIB` wildcard) and the prototype to the right header in `user/include`. A new system call also needs an entry in `SYSCALLS` in `lib/include/uapi/syscall.h` and a kernel implementation. A new shell builtin is a function in `user/bin/esh/builtins.c` plus an entry (with its one-line help) in the `builtins[]` table.

**A program from several files:** put the sources in `user/bin/NAME/`; the `UMULTI` rule links every `.c` there into `/bin/NAME` (`esh` and `edit` are built this way). Extra names are hard links added to `FS_FILES`, as for `vi`.

## Debugging and observability

- **Fault reports.** When a program dies from a fault it does not handle, `user_fault` (`kernel/proc/proc.c`) logs:
  - the signal and the cause, with a diagnosis: `NULL pointer dereference` (address below one page), `kernel address`, `stack overflow (just below the 8192 KiB stack)` (within 1 MiB below the stack), `VMA 'text' is r-x`, or `address not in any mapping`. Illegal instructions show the instruction bits;
  - `pc`/`ra`/`sp`, with `pc` symbolized;
  - a symbolized user backtrace (`proc_user_backtrace`, up to 64 frames, recursion collapsed), which needs the frame pointers that `UCFLAGS` keep;
  - the memory map.

  `segv` shows each kind. The shell then prints the signal description (`esh: segmentation fault (core dumped)  segv null`) and sets `$?` to `128 + sig`.
- **strace.** `strace CMD` (eutils applet), `dbg_strace(1|2)` from code (2 also follows forks), or `strace <pid> [on|off|follow]` in the monitor. One line per call, decoded with the format strings in `SYSCALLS`, e.g. `[4 hello] write(1, "hello ..."..., 49) = 49`; errors show the `E*` name and message. The output goes to the kernel log/console, not the program's stderr.
- **`dbg_*` hooks** (`eunuchs.h`, also the `dbg` applet):
  - `dbg_mark(msg)`: a trace event plus a log line. `utests` marks each test, and `malloc_die` marks aborts;
  - `dbg_break()`: stop in the kernel monitor with this process current;
  - `dbg_ps()`, `dbg_files()`, `dbg_vm()`: dump the process table, this process's descriptors, or its memory map to the console;
  - `dbg_fscrash(point)`: crash-consistency testing;
  - `dbg_profile(op, arg)`: the profiler (`profile run CMD` is the easy way to use it).

  `dbg_break`, `dbg_fscrash` and `dbg_profile` reach beyond the calling process and fail with `EPERM` unless the caller is root.
- **procfs.** `/proc/<pid>/status` (credentials, pgid/sid, stopped, signal masks and dispositions), `maps`, `fds`, `stack` (kernel stack), `ustack` (symbolized user backtrace of a live process), `cmdline`; `/proc/self`.
- **Monitor** (`Ctrl-]`): `procs`, `ubt <pid>` (user backtrace from the saved trap frame), `vm <pid> [va]`, `files <pid>`, `strace <pid>`, `kill <pid>`, `tty` (foreground group, termios, queued input). `dbg_break()` stops in the monitor; `c` continues. An `ebreak` is a SIGTRAP (fatal unless traced or handled).
- **`db`**: a source-level debugger for user programs, built on `ptrace` ([14](14-debugger.md)).
- **GDB.** `make debug` then `make gdb`; `eu-procs` lists processes. For source-level debugging of a program, `add-symbol-file build/user/bin/<prog>` (no offset is needed because every program is linked at `0x10000`). Since all programs share that address range, a breakpoint on a user address fires in whichever process is running there, so combine it with a condition or use `dbg_break()` in the program instead. `__restore_rt` has no CFI (`.eh_frame` is discarded anyway), so GDB may stop unwinding at a signal handler's caller.
- **Profiling.** `profile run CMD` gives a quick report with user functions symbolized; `profile dump` plus `make flamegraph` on the host symbolizes user frames from `build/user/bin`.
- **Heap.** `malloc_stats()` prints bytes in use and heap size; `/proc/<pid>/maps` shows the `heap` VMA. A `0x6b6b6b6b...` value in a register or a crash address almost always means use after free.
- **Shell.** See [12-shell.md](12-shell.md#debugging-and-observability): `set -x`, `whence -v`, `typeset -p`, `jobs -l`.

## Limitations and known issues

libc:

- **`malloc`** notices an overrun only when the block is freed or reallocated, and only within the canary; a block's poison is checked only when it is reused. It never shrinks the heap.
- **`unsetenv` leaks** the strings `setenv` allocated (and `setenv` the ones it replaces).
- **stdio.**
  - Nothing is flushed on `_exit` or a crash (see Concurrency).
  - stdout is line-buffered even into a pipe or file, which costs one `write` per line for programs that print a lot.
  - `ungetc` gives multi-character pushback only by backing up over characters still in the read buffer (which is what `scanf`'s read-ahead needs); pushing back a character that is not the one just read works once.
  - `vfprintf` returns -1 while an earlier error is still set on the stream; `fread` does not check `size * n` for overflow; `freopen` keeps the old buffering mode and does not accept a NULL path.
  - No `popen`/`pclose`, `fmemopen` or `open_memstream`; no wide-character I/O.
- **`execvp`** builds up to 255-byte paths, but the kernel accepts only 128-byte paths in `execve`. It returns immediately on any error other than `ENOENT` (e.g. `EACCES` in an early `PATH` entry), and an empty `PATH` component becomes `/file` instead of the current directory.
- **Not reentrant**: `errno`, stdio buffers, malloc and static result buffers (see Concurrency).
- **Small inaccuracies**: `dup2(fd, fd)` returns `fd` without checking that it is open; `gmtime_r` is wrong for negative times, and so are `timegm` and `mktime`, which normalize through it; `kstrtoul` (the kernel helper still exported through `string.h`) does not detect overflow or set `errno`; `strtod` sets `ERANGE` on overflow but not on underflow; `select` does not update the timeout; `fcntl`/`ioctl` always read a third argument even when the caller passed none.
- **Floating point and maths.**
  - `printf` produces at most 17 significant digits (the rest are zeros), so it does not print the exact decimal value of large doubles as glibc does; `%a` with a precision rounds half up.
  - `math.c` is slow (software `long double`). Trigonometric arguments above 2⁶⁰ are first reduced modulo 2π with `fmodl`, which is only as exact as the `long double` value of 2π (no Payne–Hanek reduction), so `sin(1e300)` is not correctly rounded. `log1p` loses about three digits for |x| ≥ 1e-5.
  - `frexpl` halves one step at a time, so `log` of a value near 1e308 takes about a thousand software divisions.
- **Regular expressions.**
  - Patterns with back-references are matched leftmost-first by backtracking, with a 2,000,000-step limit per start position.
  - Only 9 groups are reported. Large counted repetitions (`(a{100}){100}`) exceed the 10,000-instruction program and are refused with `REG_ESPACE`.
- **Header inconsistencies**: `WUNTRACED`/`WNOHANG` are defined in both `sys/wait.h` and the uapi headers; `MSG_NOSIGNAL` exists only in `sys/socket.h`; the `SA_RESTART` comment in `uapi/signal.h` contradicts the kernel's behaviour.

Commands:

- **`tail` ignores a failed `realloc`.**
- **Commands read one byte per system call**: `esh` when reading commands from a pipe or the `read` builtin (so that input meant for later commands stays unread). `top` writes one byte per call. This is slow, and very visible under `strace`.
- **The editor** (beyond the missing features listed in [its section](#the-editor-vi-and-emacs)):
  - `:{range}w FILE` writes the whole buffer, and `:w !cmd` writes a file named `!cmd` (use `:{range}!cmd` to filter instead). `:g` runs only `d`, `s` and `p` (the default, which reports the count).
  - Macros, `.` and `:normal` cannot drive the `:` and `/` prompts (the prompt reads the terminal directly), so a recorded `:s///` waits for the user on replay. `N.` repeats the whole previous command N times (`3dd` then `2.` deletes six lines). `f`, `t` and `r` take one byte, not one UTF-8 character.
  - Registers `"1`–`"9`, `"_`, `"-` and appending with `"A` are not implemented; any other register name means the unnamed one. Marks do not move when lines are inserted or deleted above them.
  - In emacs, undoing back to the saved text does not clear the modified flag.
- **`ps`'s user and group lookup reads only 2047 bytes** of `/etc/passwd`.
- **`httpd`**: a directory listing is cut at 64 KiB; there is no URL decoding and no access control.
- **Accounts.** No password ageing (the shadow fields are kept, not used), no lock-out beyond the 1 s pause, no `usermod`, no lock file against two writers, and `su` always changes to the home directory. Salts come from the clocks until there is a `/dev/urandom`. `rshd` sends passwords in the clear and its sessions have no terminal, so there is no `^C`, job control or line editing.

## Potential improvements

1. **Stronger allocator checks** — Done: a tail canary, the poison checked on reuse and a FIFO quarantine (see malloc heap). A guard-page mode (one block per page, as Electric Fence) would catch overruns and reads at the faulting instruction. Impact: medium. Effort: medium.
2. **Flush stdio before `fork`** — Done.
3. **Use stdio in the line readers, and regex in `grep` and `more`** — Done: `grep` (`-E`, `-F`, `-e`, `-w`, `-x`, `-l`, `-o`, `-H`, `-h`) and `head` read through stdio, and `grep` and the pager's search use `regcomp`.
4. **Finish `eutils` argument handling** — Check `realloc` in `tail`, read several files in `head`/`tail`/`tee`, and give `mv` `-i`/`-n`. Impact: low. Effort: small.
5. **Harden `httpd`** — Decode `%XX` in paths, add simple access control (an allow-list of directories, or `/proc` off by default), and stream directory listings instead of cutting them at 64 KiB. It is the one program reachable from the host network by default. Impact: medium. Effort: small.
6. **Keep `execvp` and kernel limits consistent** — Return `ENAMETOOLONG` early for paths over the kernel's 128 bytes, keep searching `PATH` after `EACCES` (remembering the error), and treat empty `PATH` components as `.`. Impact: low. Effort: small.
7. **Make signal handlers safer to write** — Save and restore `errno` around handler invocation in a libc trampoline, and document which libc functions are safe in handlers. Optionally add `SA_RESTART` to `signal()` to match BSD/glibc behaviour. Impact: low. Effort: small.
8. **POSIX leftmost-longest matching** — Done with a Pike VM, except for patterns with back-references, which still backtrack (leftmost-first, with the step limit). Impact: low. Effort: medium.
9. **Editor: drive prompts from the key queue** — Let macros, `.` and `:normal` feed the `:` and `/` prompts through the same queue as other keys, honour ranges in `:w` and support `:w !cmd`. Impact: medium. Effort: small.
10. **Editor: the missing big pieces** — Split windows (`C-x 2`/`:split`) sharing buffers; visual block mode; numbered and append registers; `fill-paragraph`/`gq`; emacs keyboard macros (`C-x (`); marks that follow edits; persistent undo across saves (clearing the modified flag at the saved state). Impact: medium. Effort: large.
11. **Editor: safer saving** — `fsync` the temporary file before the `rename` (it waits for the next log commit now), keep the owner, honour the umask for new files, and warn when the file changed on disk since it was read (compare `st_mtime`). Impact: medium. Effort: small.
12. **Unwind info for `__restore_rt`** — Add `.cfi_signal_frame`-style annotations (and keep a minimal `.eh_frame` for it) so GDB can unwind through signal handlers. Impact: low. Effort: small.
