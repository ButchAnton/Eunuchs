# Potential improvements

A prioritized list of what could be better in Eunuchs, gathered while documenting every subsystem from its source. It has four parts:

1. Bugs found during that review, by severity: [section 1](#1-bugs-found-while-documenting).
2. The improvements most worth doing, ranked: [section 2](#2-top-recommendations).
3. Patterns that repeat across subsystems: [section 3](#3-cross-cutting-themes).
4. Improvements by subsystem, with links to their detailed write-ups: [section 4](#4-improvements-by-subsystem). Larger directions for the system as a whole close the list: [section 5](#5-larger-directions).

**Legend:**
- **Impact** (H/M/L): how much it matters for correctness, robustness, security or usefulness.
- **Effort** (S/M/L): small is under a day, medium a few days, large a week or more.
- ✔ **verified**: confirmed by reading the code during the review. Everything else is a finding from reading the code that has not been reproduced by a test yet.

Each subsystem document in [subsystems/](subsystems/) ends with its full list, giving the reasoning and exact code locations for every item; this page summarizes and ranks them.

## 1. Bugs found while documenting

None of these show up in `make test` or `make ci` today. Most need an unusual input, a race window, or a configuration the tests don't use. That is also an argument for the testing improvements in section 2.

### 1.1 Security

All six (S1–S6) are fixed: see [1.6](#16-fixed-since-the-review). The terminal checks still open are listed under wrong behavior below.

### 1.2 Hangs and deadlocks

All of H1–H9 are fixed: see [1.6](#16-fixed-since-the-review).

### 1.3 Memory or data corruption

All of C1–C13 are fixed: see [1.6](#16-fixed-since-the-review).

### 1.4 Wrong behavior

All fixed: see [1.6](#16-fixed-since-the-review). The review's list was:
- signals: `kill` of a running process, `SA_RESTART` and `nanosleep`, `SA_NOCLDSTOP`, a signal lost in `fork`;
- init: exiting before its kernel waiter registered, unreaped orphans;
- TCP: Karn's rule, the RST sequence number, ACK/RST information with a zero window, `shutdown` in SYN-SENT, ECONNRESET and `SO_ERROR`;
- network log levels; terminal ioctls and pty ownership;
- the filesystem: pipes and `O_NONBLOCK`, 59-byte names, `access`;
- the profiler: its recorded rate, a failed dump, user frames of other threads;
- the build and tests: boot option overrides and silent truncation, `fs.img` and compiler-flag dependencies;
- statistics counters updated without atomics.

### 1.5 Documentation and code hygiene

These were all reported by the reviews:
- stale comments: the monitor's "end of boot" entry, `console_getc` "Phase 3", the UART's "console ring", `.ksyms` "after .bss", the devfs list, `trap.h` "trap.S", `SA_RESTART` in `uapi/signal.h`, and `echod`'s logging claim;
- dead code: `uart_disable_rx_irq`, `sockets_print`, the `FIONREAD` define, the `quiet` variable in `test_tcp.c`;
- duplicated constants: `WNOHANG`/`WUNTRACED`, and `hartids[8]` sized by coincidence with `MAX_CPUS`;
- four places that assume a 10 MHz timebase while `timer_init` has no fallback.

The stale statements in `docs/` were fixed during the review; the comments in the source are still to do.

### 1.6 Fixed since the review

- **H5, spurious end-of-file on the terminal.** The TTY input queue now stores `^D` as a marker entry (`Q_EOF`) in line with the text, and one counter of line ends is kept right by every push and pop, in every mode ([07](subsystems/07-devices-and-tty.md#tty-read-tty_read)).
- **Flaky `tcp_loopback_echo`.** A blocking TCP `send` returned a short count when the send buffer filled, so the test's echo server (and `echod`) gave up on a "short" `write` and reset the connection, about one boot in seven. Blocking sends now wait until all the data is queued, as on Linux. The test's client uses a non-blocking socket for its `poll` loop, and its server loops on `write`.
- **mkfs file modes.** mkfs now takes file modes from the host: 0755 for executables, 0644 for everything else (`/etc/passwd` included).
- **The kernel could have used floating point.** It was compiled for `rv64gc` while saving no FP state. It is now built for `rv64imac_zicsr_zifencei`/`lp64`, so the compiler cannot emit an FP instruction in kernel code; `fp.S` is the only kernel code that touches the FP registers ([11](subsystems/11-build-and-testing.md#compiler-flags-and-why)).
- **`sync` and `fsync` did nothing.** An operation that ends while others run waits in the log until the last of them commits, so a `write()` could return uncommitted. Now `log_sync` waits for the next commit, holding new operations back meanwhile so a stream of writers cannot starve it; `sync` covers every filesystem, `fsync` the file's, and `reboot(2)` syncs first ([06](subsystems/06-filesystems.md#descriptor-tables-and-file-system-calls-filec)).
- **Editor and libc bugs found while documenting them**: `vi -R` argument order, `:g` without a command, `:noh`, out-of-range addresses, `:wq` with other modified buffers, `:%m0`, `:r !cmd` with no output, pasting macro registers, prompt histories, emacs `C-x C-c`'s prompt, `M-` digit arguments and `M-%` with an empty replacement; `fscanf` losing read-ahead (now `ungetc` backs up in the buffer); prefix-matched regex class names; `round`, NaN and huge arguments in `math.c`; misplaced declarations in `unistd.h`.
- **H1, transactions and inode locks in both orders.** `vfs_open` (`O_TRUNC`), `chmod_inode`, `do_fchownat` and `do_utimensat` took the inode lock before `fs_begin_op`, which could deadlock waiting for log space. They now begin the transaction first, as writes do ([06](subsystems/06-filesystems.md)).
- **C10 and the old shell's wrong behavior.** The shell was replaced by [esh](subsystems/12-shell.md). It expands each command when it runs, applies redirections to builtins, has its own state per `source`, and frees per-command memory. It has no fixed word limits, and doesn't use process groups when not interactive.

- **Security, S1–S6.**
  - S1: `kill` checks permission (`may_signal`).
  - S2: exec checks, takes the setuid identity from, and reads the bytes of one locked inode (`vfs_read_inode`), so a rename between lookups no longer matters.
  - S3: the ELF loader checks every offset and size without overflow, requires `phentsize`/`shentsize` to match and the tables to be aligned; the symbolizer bounds the symbol and string tables and every name.
  - S4: `DBG_BREAK`, `DBG_FSCRASH` and `DBG_PROFILE` are for root.
  - S5: `strace_enter` clamps its length after every append and always ends the line with a NUL.
  - S6: the device-tree parser checks the header's blocks against `totalsize`, every token, name and value against the structure block, string offsets and NULs, and cell counts.
- **Hangs, H2–H9.**
  - H2: the copy-on-write retry applies only to faults inside `uaccess.S` (`__uaccess_start`–`__uaccess_end`), not to `safe_read_*`.
  - H3: `net_kick` sets a flag that netd exchanges after `prepare_to_wait`, and netd sleeps only if no kick came and no packet is queued.
  - H4: `stack_overflow` clears `overflow_sp` after reading it.
  - H6: `trace_dump_file` and `profile_report` use static buffers; `profile_start` refuses while the world is stopped unless its buffers exist, and `profile clear` keeps them then.
  - H7: `tcp_loopback_echo` stops and reports when `poll` times out or a write fails; `stress`'s TCP round waits at most 10 s to accept or read, and kills a stalled sender.
  - H8: persist probes give up with `ETIMEDOUT` after `MAX_RETRIES` unanswered probes (any ACK resets the count), freeing orphans ([08](subsystems/08-networking.md)).
  - H9: an idle CPU waits unless the run queue holds a thread it may run; threads bound elsewhere wake their own CPU.
- **Corruption, C1–C13.**
  - C1: every page of a free buddy block carries `PG_BUDDY`, so freeing a page merged into a larger free block is caught ("now inside a larger free block").
  - C2: `iput` marks a freed inode invalid before unlocking it, so `iget` rereads it.
  - C3 was already fixed when the review was written (the error is taken before `iunlockput`).
  - C4: `alloc_lock` guards the allocation hint and the free counts.
  - C5: a failed read leaves the buffer invalid and zeroed and marks it `error`, which the log refuses; commits check every write and flush the disk (virtio-blk `FLUSH`) after the log and after the header; a failed install keeps the header so recovery replays it ([06](subsystems/06-filesystems.md)).
  - C6: each operation's log blocks are counted against `opmax` (`MAXOPBLOCKS` plus the bitmap blocks) and reported once if exceeded; `free_ind` no longer logs indirect blocks it frees whole, so deleting a large file fits.
  - C7: `virtq_get` fences between reading `used->idx` and the ring entry.
  - C8: virtio-net counts posted receive buffers and refills the ring after every receive interrupt and send.
  - C9: a restart never follows `rt_sigreturn`.
  - C11: `httpd`'s listing appends through a clamping `add()`.
  - C12: `proc_spawn` unlinks the process before freeing it on failure.
  - C13: the FIN counts as acknowledged only when the ACK passes its sequence number. Testing this found that **simultaneous open never completed**: SYN-RECEIVED dropped the peer's SYN-ACK. It now completes the handshake, and a close in SYN-SENT or SYN-RECEIVED is deferred until the connection is established (RFC 9293). New host tests cover both and the persist timeout.

- **Wrong behavior (1.4).**
  - Already fixed when this round looked at them: `SA_NOCLDSTOP`; `nanosleep`'s deadline across a restart; `shutdown(SHUT_WR)` in SYN-SENT; ECONNRESET and a one-shot `SO_ERROR` (`tcp_take_error`); pipes and `O_NONBLOCK`; 59-byte names in `getdents64`; `access` with the real ids; the profiler's real rate and a failed dump restarting it.
  - Signals: a signal to a process running on another CPU sends that CPU an IPI, so it is delivered at once. A forked child is listed (`proc_link`) only once it is complete, so no signal sent meanwhile is lost.
  - Init: `proc_spawn(..., waited)` marks init as kernel-waited before it runs, so an init that exits at once no longer panics. When init itself exits, its zombie children are freed, and its live ones free themselves when they exit (`orphan`, `thread->free_after_exit`).
  - TCP: Karn's rule holds after a timeout (only new data is timed); RSTs carry `snd_max`; with our window shut, a segment at `rcv_nxt` still has its ACK and RST processed. `net_log` takes kernel log levels (state changes at `log=net:debug`, drops at `trace`).
  - Terminals: `TIOCSPGRP` wants a process group of the caller's session (`EINVAL`, `ESRCH`, `EPERM`); `TIOCSCTTY` refuses a terminal that is another live session's unless root steals it with argument 1. A pty slave belongs to the opener of `/dev/ptmx` (mode 0620); `chown` and `chmod` move it, `grantpt` gives it to the caller, and `login` and `sshd` give it to the user. Other `/dev` nodes refuse `chown` and `chmod` (`EPERM`).
  - Backtraces of other threads look up user frames in that thread's program (`backtrace_print_thread`).
  - Boot options: a key given twice takes its last value, so `make test APPEND=...` overrides a stage; the command line holds 1023 bytes and 64 words, with a warning at boot when it is cut.
  - Build: objects depend on stamp files of their compiler flags (`build/.flags-kernel`, `.flags-user`), and the disk images on the Makefile.
  - Statistics counters shared between CPUs use `STAT_ADD` (relaxed atomics).
- **Test infrastructure (section 2, items 11, 14, 15 and 16).**
  - Hangs become failures: a kernel test running longer than `ktest.timeout=` (30 s) panics with its name and every CPU's backtrace, each test prints its time, and no `make test` stage may run longer than `--stage-limit` (900 s).
  - Deadlock detection: the hung-thread detector also reports a user process's uninterruptible wait-queue sleeps (disk I/O, the log, semaphores) over `hung=`. A soft-lockup detector (`softlockup=`, 20 s) reports threads that run in the kernel without sleeping or returning to user mode. A thread that exits, or returns to user mode, holding a mutex (or a spinlock) panics. Every `make test` stage but the kernel tests fails on `HUNG THREAD` or `SOFT LOCKUP` in its log.
  - Fault injection: `kmalloc.fail=`, `page.fail=` and `blk.fail=` (every user process but init), `/proc/fault`, and the `fault` command for one command's process tree. A `make test` stage runs a workload under each. Its first runs found `getdents64` and `rename` using `iget` results without a NULL check.
  - `make test` writes `build/test-results.json` and JUnit `build/test-results.xml`; `make gdb-check` runs every `eu-*` GDB command against a booted system (also a `make ci` step).
  - A bare `make` builds again: `FORCE:` had become the first rule, and so the default goal (now `.DEFAULT_GOAL := all`).
- **Disk write errors and `fsync` (section 2, item 13).** Read errors, checked commits and virtio flushes were already in place (C5); what was left:
  - A lost write (a commit that cannot reach the disk, or a change to a block that could not be read) goes through `fs_io_error`, which by default makes the filesystem read-only (`fs.errors=remount-ro|continue|panic`): changes fail with `EROFS` until `mount -o remount,rw`. `mount(2)` honours `MS_RDONLY` and `MS_REMOUNT`, `mount` takes `-o ro`, `-o remount,ro|rw`, `-r` and `-w`, and `/proc/mounts` shows `rw`, `ro` or `ro,errors`.
  - Blocks whose write home failed stay pinned in the cache and are carried into the next transaction. Before, the next commit overwrote the kept log while the buffers could be evicted and re-read stale, losing the change (fsck found orphans). With nothing running, `sync`, remount and unmount commit them.
  - `fsync` waits only for the transaction that last changed the file (`dirty_seq` per inode), reports lost writes with `EIO` once per open file, and sends `Tfsync` on 9P shares; `sync FILE...` fsyncs files.
  - `efs_alloc_inode` gives the inode back when `iget` fails (it leaked an orphan), and a write-only disk fault point (`blkw.fail=`, `fault -w`) makes write errors without read errors.
  - The fault-injection stage's workload wrote to `/root`, which the image lacks, so it never wrote a file; it uses `/tmp` now, which is how it found the last two bugs, and it checks the read-only states.
- **C library hardening (section 2, item 19).**
  - `malloc` checks a tail canary (at least 8 bytes of `0xfd` after the size asked for) in `free` and `realloc`, checks the `0x6b` poison when a freed block is handed out again (reporting the offset of a write after free), and keeps freed blocks in a FIFO quarantine (64 blocks or 256 KiB) before reuse; `MALLOC_CHECK_=0` turns these off. `realloc` shrinks in place.
  - The `fork` wrapper flushes every stdio stream first, so buffered output is not written twice.
  - Regular expressions without back-references are compiled to a Pike VM: POSIX leftmost-longest matching (`a|ab` on `ab` is `ab`) in time linear in the subject, with no step limit or deep recursion; patterns like `(a*)*b` or `(x+x+)+y` no longer blow up. A program over 10,000 instructions is refused with `REG_ESPACE`. Back-references still backtrack.
  - `grep` is rewritten on the libc regex and stdio: `-E`, `-F`, `-G`, repeatable `-e`, `-w`, `-x`, `-l`, `-o`, `-H`, `-h`, lines of any length. `head` reads through stdio, and the pager's `/` and `?` searches are extended regular expressions.
- **The rest of the test infrastructure (section 2, items 7, 12, 14 and 15).**
  - Line-discipline tests: `kernel/tests/test_tty.c` drives a pty from kernel tests (erase, kill, word erase, `^V`, `^D` placement, switching canonical mode with a partial line, echo, the 1023-byte line limit); `TCSETS`'s work moved to `tty_set_modes` for them.
  - Test selection: `run_tests.py --only` takes shell patterns and brings the stages a stage needs (`persistence` brings `kernel+user tests`), `--from` starts at a stage and `--list` prints them (`TEST_ONLY`, `TEST_FROM`, `make test-list`); `utest=only:PREFIX,...` runs some user tests, and `ktest=` takes several prefixes.
  - The hung-thread detector watches kernel threads' uninterruptible waits too; only waits for work (`wait_event_idle`: netd, kswapd, kinit) are left alone.
  - `fs.logsize=` makes the efs log smaller, and a `small log` stage runs the stress load with one operation's worth of log; a `boot-wide faults` stage runs it with `kmalloc.fail`, `page.fail` and `blkw.fail` from boot (so `make ci` does too). Its first runs found `pipe_create` panicking when a file allocation failed.

## 2. Top recommendations

Ranked by value for effort. The first group is mostly small fixes for the bugs above. The second makes future bugs cheaper to find. The third extends the system.

**Fix (small, high value):**

| Rank | Improvement | Impact | Effort | Bugs |
|---:|---|:-:|:-:|---|
| 1 | Permission checks: `kill`, `SYS_debug`, `TIOCSCTTY`/`TIOCSPGRP`: done, see 1.6 | H | S | S1, S4 |
| 2 | Exec from the already-checked inode; harden the ELF parser and symbolizer: done, see 1.6 | H | S | S2, S3 |
| 3 | One lock order for transactions (`fs_begin_op` before `ilock` everywhere): done, see 1.6 | H | S | H1 |
| 4 | Make double frees of coalesced pages detectable (poison and flag every page of a free block): done, see 1.6 | H | S | C1 |
| 5 | Limit the uaccess retry to `copy_*_user` instructions (a separate exception table or flag): done, see 1.6 | H | S | H2 |
| 6 | Fix `strace_enter` bounds; clear `overflow_sp` after reporting: done, see 1.6 | H | S | S5, H4 |
| 7 | Line-discipline unit tests (`KTEST`s feeding `tty_input`): done, see 1.6 | M | S | |
| 8 | Fix netd's lost kick (check for work after `prepare_to_wait`, under the lock): done, see 1.6 | H | S | H3 |
| 9 | Fix the inode reuse race and the `vfs_read_all` use-after-free; take `alloc_lock`: done, see 1.6 | H | S | C2–C4 |
| 10 | No allocation in monitor paths (preallocate, or refuse while the world is stopped): done, see 1.6 | H | S | H6 |

**Make bugs cheaper to find:**

| Rank | Improvement | Impact | Effort |
|---:|---|:-:|:-:|
| 11 | Turn hangs into failures: done, see 1.6 | H | S |
| 12 | Stage and test selection: `run_tests.py --only/--from/--list`, `utest=only:<prefix>`, let `APPEND` override stage options: done, see 1.6 | H | M |
| 13 | Propagate I/O errors through the buffer cache and log; add virtio flushes and a per-file `fsync`: done, see 1.6 | H | M |
| 14 | Wider deadlock detection: done, see 1.6 | H | M |
| 15 | Fault injection for allocations and the disk, a small log, boot-wide failures in `make ci`: done, see 1.6 | M | M |
| 16 | Machine-readable test results and `make gdb-check`: done, see 1.6 | M | S |

**Extend:**

| Rank | Improvement | Impact | Effort |
|---:|---|:-:|:-:|
| 17 | Shell: regular expressions for `[[ =~ ]]`, extended globbing and glob qualifiers | M | M |
| 18 | TCP: NewReno fast recovery, delayed ACKs and Nagle, window scaling with configurable buffers | M | M |
| 19 | User-space C library: malloc with checked poison, canaries and delayed reuse; flush before `fork`; POSIX leftmost-longest regex; `grep -E` on the libc regex: done, see 1.6 | H | M |
| 20 | Scheduler: per-CPU run queues, or at least last-CPU affinity; split `sched_lock`; ticket spinlocks | M | L |

## 3. Cross-cutting themes

Patterns that showed up in several independent reviews. Fixing them as patterns, with a helper, a rule and a check, is cheaper than fixing each instance.

1. **Silent truncation and fixed tables.** Examples:
   - the command line (32 words, 256 bytes) and the `log=` spec (128 bytes);
   - reserved regions, harts and virtio devices (8 each);
   - ppoll wait registrations (128) and the environment (63 entries);
   - `getdents64` names, `httpd` files over 64 KiB;
   - the ARP and lockdep class tables.

   Several of these drop data with no message; a dropped reserved region could even hand firmware memory to the allocator. A `WARN_ONCE`-style helper that reports the first truncation per site would make all of them visible at boot or at first use.
2. **Statistics without synchronization.** Counters were updated from several CPUs without atomics; `STAT_ADD` (a relaxed atomic add in `types.h`) now covers the known ones. New shared counters should use it.
3. **Missing privilege checks around debugging features.** The debug system call, `DBG_FSCRASH` and semihosting dumps are all reachable from any user. One rule ("debug operations that affect the machine require euid 0") plus a check in `do_debug` covers them.
4. **Error paths that are rarely exercised.** Failure paths that leak memory, leave dangling list entries or report the wrong errno: `start_cpu`, `proc_spawn`, `virtq_init`, `vma_unmap`, `copy_strv`, and `KT_ASSERT` returning without cleanup. Fault injection (`fault`, `kmalloc.fail=`, `page.fail=`, `blk.fail=`) now exercises allocation and disk failures from user processes; its `make test` stage found two unchecked `iget` results, an inode leaked when `iget` failed, and lost writes after a failed commit.
5. **Documentation drift.** The reviews found about a dozen stale comments. A short "invariants and assumptions" block at the top of each source file, kept in sync with the subsystem documents, and a docs review step in `make ci` would help (for example, grepping the docs for file and function names that no longer exist).
6. **Lock rules that the tools can't see.** lockdep checks spinlocks and mutexes, but not log space (H1), the netd wait (H3) or the stop-the-world interactions (H6). Each could be annotated, or checked by a lockdep "pseudo-lock" (Linux models such waits as locks for exactly this reason).

## 4. Improvements by subsystem

Condensed. Each document's last section has the detail, code locations and reasoning.

### [Boot and platform](subsystems/01-boot-and-platform.md#potential-improvements)
- The boot loader: read the memory size from the device tree instead of assuming RAM at `0x82000000`; choose a kernel (a menu, or a `/boot/default`) and pass a command line; legacy virtio; the DTB's `status` and address cells (L/S).
- Honor `status = "disabled"`, every `reg` entry and every memory node (M/M).
- Warn whenever a fixed table overflows (M/S).
- Don't hold `log_lock` with interrupts off across polled UART output (M/M).
- Structured log records with sequence numbers, and a streaming `/dev/kmsg` (M/M).
- Symbol sizes (and optionally data symbols) in `.ksyms` (M/S).
- Smaller items (L/S):
  - validate numeric boot options;
  - one timebase helper that fails early if the timebase is missing;
  - a fallback when SBI SRST is missing, and the SBI DBCN early console;
  - harden secondary-hart bring-up;
  - a build id instead of `__DATE__`.

### [Memory](subsystems/02-memory.md#potential-improvements)
- Emit the declared `mm` trace events (M/S).
- Clear `SUM` on kernel trap entry (M/S).
- Allocate slab pages outside the cache lock (M/S).
- Word-at-a-time user copies (M/M).
- Ranged and ASID-targeted TLB shootdowns (L/S).
- Swap readahead and clustered writes; shared anonymous memory; truncation that unmaps pages beyond the new end (M/M).
- Per-CPU page and object caches (M/L).
- Host tests for the slab and `uvm` logic (M/M).
- Smaller items:
  - failure-atomic `vma_protect` across VMAs, remote `fence.i` only to harts that ran the process, robust `ioremap`, atomic statistics (L/S);
  - a boot option to slim down slab debugging (L/M).

### [Traps, interrupts and system calls](subsystems/03-traps-interrupts-syscalls.md#potential-improvements)
- Sstc timer and tickless idle (M/M).
- Spread device interrupts across CPUs, with PLIC contexts from the device tree (M/M).
- Save FP registers only when `sstatus.FS` says they are dirty (L/S).
- Smaller items (L/S): `TF_*` offsets generated from C; prompt signal delivery to running processes; `missed_ticks` and per-syscall statistics; a sorted exception table.

### [Threads, scheduling and SMP](subsystems/04-threads-scheduling-smp.md#potential-improvements)
- Ticket or test-and-test-and-set spinlocks (M/S).
- A generic `wait_event_timeout` (M/S).
- Split `sched_lock` (M/M).
- Better lockdep classes, and keep checking in warn mode (M/M).
- Per-CPU run queues or last-CPU affinity (M/L).
- Smaller items: fix the `start_cpu` failure path; validate `kthread_bind`; a time-based spin timeout; mutex fairness; print hung reports without holding `sched_lock`.

### [Processes and signals](subsystems/05-processes-and-signals.md#potential-improvements)
- Explicit restart state (M/S).
- Interrupts on during fatal faults (M/S).
- SIGCHLD and orphaned-group semantics: `WCONTINUED`, SIGHUP (M/M).
- Complete TTY job control (M/M).
- Shared program text instead of one 4 MiB `kmalloc` per image (M/L).
- Smaller items: a pid hash with pid reuse; `setresuid`; `sigaltstack` and `SA_SIGINFO`.

### [Filesystems](subsystems/06-filesystems.md#potential-improvements)
- One transaction lock order (H/S).
- Inode reuse race (H/S).
- `vfs_read_all` use-after-free (M/S).
- Free very large files over several transactions (M/M).
- Ordered-mode journaling so file data isn't logged (H/L).
- An inode cache with hashing (M/M).
- Validate geometry at mount and in fsck; let fsck replay a committed log (M/S).
- A mount table (`/etc/fstab` or a `mount` call) instead of the fixed partition names and the fixed `/mnt/<tag>` 9P mounts and `/dev` nodes for every disk (M/M).
- 9pfs: reclaim nodes and fids (never freed today); attribute or dentry caching; map host uids; symbolic links; names longer than 59 bytes (M/M).
- Pipe `O_NONBLOCK` and atomic writes (M/S).
- Smaller items: `getdents64` names; harden `vfs_getcwd`; `eu-files` for pipes.

### [Devices and the terminal](subsystems/07-devices-and-tty.md#potential-improvements)
- Export the driver counters (M/S).
- virtqueue config generation, reset wait (M/S).
- Per-request block completion (M/S).
- Interrupt-driven, buffered UART output (M/M).
- Smaller items: `/dev/diskN` for every disk; `EVENT_IDX` and batched kicks; scatter-gather I/O; a driver registry.

### [Networking](subsystems/08-networking.md#potential-improvements)
- An orphan lifetime limit (M/S).
- No `copy_from_user` under `net_lock` (M/S).
- Socket API gaps: `SHUT_WR`, `SO_ERROR`, `FIONREAD`, `SO_RCVTIMEO` (M/M).
- NewReno (M/M).
- Delayed ACKs and Nagle (M/M).
- Window scaling (M/M).
- Smaller items: generate and honor ICMP errors; buffer-health counters; better demultiplexing and TIME_WAIT reuse; RFC 6528 initial sequence numbers and RFC 5961 challenge ACKs; dead code.

### [Debugging internals](subsystems/09-debugging-internals.md#potential-improvements)
- Self-describing trace dumps (M/S).
- A Python decoder that matches `trace.c` (M/S).
- Data symbols (M/S).
- Monitor commands registered through a linker section (M/M).
- A ring mode for the profiler (M/M).
- Leak checks in `ktest` (M/M).
- Smaller items: full trace dumps while stopped; semihosting in replays; a sorted symbol index.

### [User space](subsystems/10-user-space.md#potential-improvements)
- Payne–Hanek argument reduction for `sin`/`cos`/`tan` of huge arguments (L/S).
- Harden `httpd` (M/S).
- The editor:
  - macros, `.` and `:normal` through the `:` and `/` prompts; ranges in `:w` and `:w !cmd` (M/S);
  - split windows, visual block mode, numbered and append registers, `fill-paragraph`, emacs keyboard macros (M/L);
  - safer saving: `fsync`, owner and umask, warn when the file changed on disk (M/S);
  - smaller: marks that follow edits, wide-character widths, more syntax modes (e.g. Markdown, assembly) (L/M).
- Smaller items: a `basename` (and `dirname`) command, which does not exist yet; eutils arguments; consistent `execvp` limits; safer signal handlers; unwind information for `__restore_rt`.

### [The shell](subsystems/12-shell.md#potential-improvements)
- Regular expressions for `[[ =~ ]]` (M/S now that libc has `regcomp`).
- Extended globbing and glob qualifiers (M/M).
- More completion: program arguments, hosts, pids (M/M).
- vi mode and `bindkey` (M/M).
- Smaller items: cache parsed functions; shared history between running shells; wide characters; time zones; process substitution.

### [The native toolchain](subsystems/13-toolchain.md#potential-improvements)
- Line numbers from `-g` DWARF in kernel fault reports (M/M).
- After self-hosting (M/L): steps 1–3 are done (the assembler, user space, the kernel with `kld`). Next: build the kernel with `-g` (and check kld's debug relocations on tcc's DWARF); relaxation in kld; a terminal line longer than 255 bytes; no libgcc in the regular `libtcc1.a`; `xtcc` with full `long double` precision; tcc code quality (its kernel runs at half speed). Remaining assembler gaps: `%hi`/`%lo`/`%pcrel_*`, automatic compression, `.cfi` unwind tables, `.irpc`, `\@`.
- `make -j` (M/M); more GNU make (`define`, `$(call)`, `$(eval)`, `vpath`) (M/M).
- `tcc -run` without `mprotect` (a fallback through `/tmp` and `exec`) (L/S); a smaller `libtcc1.a` (L/S).

### [The debugger](subsystems/14-debugger.md#potential-improvements)
- Watchpoints through page protection (write-protect the page, single-step the faulting store, compare) (M/M).
- Fork and exec events (`PTRACE_O_TRACEFORK`/`TRACEEXEC`-style options), so `db` can follow children and keep breakpoints out of them (M/M).
- Separate debug files for `/bin` (`build/user/bin` DWARF installed under `/usr/lib/debug`) so the system programs debug at source level (M/S).
- CFI (`.debug_frame`/`.eh_frame`) unwinding instead of frame-pointer heuristics (M/M).
- Casts to struct and union types, and function calls, in `db` expressions (L/M).

### [Build and testing](subsystems/11-build-and-testing.md#potential-improvements)
- eudisk: keep hard links whose first name `copy` skipped; repair a damaged primary GPT from the backup; a stricter in-use check than matching QEMU's `file=` argument; save only on success in `put`; manifest paths with spaces; valid JSON for non-UTF-8 names; one place for the kernel banner key (M/S).
- The kernel and eboot: honour more than the four fixed partition names (a mount table), and let eboot use the backup GPT too (L/S).
- An fsck after the interactive and network stages (M/S).
- A cleanup-aware `KT_ASSERT` (M/S).
- A test stage with a second (home) disk (M/S).
- Smaller items: unique scratch paths; owners and modes for files in mkfs specs; host tests that don't need the cross toolchain.

## 5. Larger directions

Bigger projects that would each change what the system can do. They are listed roughly in the order they build on each other.

**Done since the review:**
- **Floating point for user programs.** User code is built for `rv64gc`/`lp64d`. The kernel enables FP per thread on its first FP instruction, saves and restores the registers at context switches of threads that use them, copies them at `fork`, resets them at `exec`, and carries them in signal frames ([03](subsystems/03-traps-interrupts-syscalls.md#lazy-floating-point-for-user-programs)).
- **A real C library.** Buffered `FILE` stdio, `printf` with floating point, `scanf`, `strto*`, `qsort`, `getopt`, `math.h`, `strftime`, `setjmp`/`sigsetjmp`, and POSIX regular expressions (BRE and ERE) ([10](subsystems/10-user-space.md#stdio-streams)).
- **Virtual memory: page cache, file mappings, swap, reclaim, ASIDs.** A page cache (efs reads go through it; `write` keeps it coherent), file-backed `mmap` (`MAP_SHARED`, `MAP_PRIVATE`, `MAP_FIXED`, `msync`), a `swap` partition with per-slot counts and a swap cache, kswapd and direct reclaim with free-memory marks and second-chance aging, `mm->lock` with faults that allocate unlocked, reuse of freed address space and empty page tables, a failure-atomic `vma_unmap`, and ASIDs ([02](subsystems/02-memory.md#the-page-cache-pagecachec)). `memhog 128` checks every word of 128 MiB (with a fork) on a 128 MiB machine.
- **Memory tools, curses and run-time swap control.** A curses library (`curses.h`: one virtual screen sent as changed cells, colors, UTF-8 and line drawing, windows, keypad decoding, resize, alternate screen); a curses `top` with CPU, memory and swap bars and paging rates; `vmstat`, `free`, `pmap`, `fincore`, `dropcache`, `swapon`/`swapoff`; new system calls `swapon`, `swapoff` (bringing every swapped page back, or failing cleanly with swap left on) and `mincore`; `/proc/stat`, the writable `/proc/drop_caches`, and per-process fault, swap and COW counts (`ps v`) ([10](subsystems/10-user-space.md#the-memory-tools-top-vmstat-free-pmap-fincore-dropcache-swapon), [02](subsystems/02-memory.md#mincore-and-drop_caches)). libc is now linked as an archive, so programs carry only what they use.
- **One partitioned disk, managed from the Mac.** The image is a GPT disk with `boot`, `boot.old`, `root` and `home` efs partitions; the kernel and eboot read the partition table, `/boot` holds the current kernel and `/boot.old` the previous one (`kinstall` in the guest, `eudisk kernel install` on the Mac). `disk.img` is updated in place by `eudisk install`, which keeps the user's files and edits; `eudisk` and the Eudisk app read and write images from the Mac ([11](subsystems/11-build-and-testing.md#disk-image-contents-fs_files-in-the-makefile)).
- **Several disks and a persistent `/home`.** Up to four virtio disks, a buffer cache keyed by disk, a log per filesystem, volume labels, and `home.img`, which survived rebuilds (since replaced by the partitioned `disk.img`, above) ([06](subsystems/06-filesystems.md#boot-and-mounting)).
- **A native C toolchain.** TinyCC runs on Eunuchs (`/bin/tcc`, with `tcc -run` through the new `mprotect`), with a sysroot in `/usr`, a POSIX `make`, and the sources of every program in `/usr/src`, rebuilt in about 6 seconds in the guest ([13](subsystems/13-toolchain.md)).
- **tcc's assembler fixed and completed** (self-hosting step 1): macros, `.irp`, section types, gas-compatible `la`/`li`/`call`, every S- and M-mode CSR, the missing instructions, rewritten compressed instructions, and a dozen silent mis-encodings fixed; checked byte for byte against GNU as by a host test ([13](subsystems/13-toolchain.md#the-assembler)).
- **A boot loader.** `eboot` (`boot/`) is QEMU's `-kernel`: it finds the root disk, loads `/boot/kernel.elf` (falling back to `/boot/kernel.old.elf`) with its own read-only efs reader that honours a committed log, checks the ELF, and jumps. With `reboot(2)` (`reboot`, `poweroff`), Eunuchs installs and boots a kernel it built itself, and `make selfhost` does exactly that ([01](subsystems/01-boot-and-platform.md#0-the-boot-loader-bootebootc)).
- **The image carries its own source tree** (`/usr/src/eunuchs`, 294 files; the image is now 64 MiB, with an inode per 32 KiB): Eunuchs rebuilds itself with no Mac at all (`cd /usr/src/eunuchs && sh tools/selfhost.sh`), and `make selfhost` builds that way, using the share only to hand the results back. `cp` gained `-r`, several sources and mode preservation ([13](subsystems/13-toolchain.md#the-source-tree-in-the-image-usrsrceunuchs)).
- **Eunuchs builds its own kernel** (self-hosting step 3). `kernel/build.mk` compiles the kernel with tcc and links it with `kld`, a new linker that reads the kernel's linker script and makes the symbol table in one pass. `make selfhost` builds user space and the kernel twice, requires identical results, and runs the test suite on the self-built kernel. On the way, eight tcc bugs were fixed, most of them silent miscompilations (an epilogue that read the saved `ra` from below `sp`, a double store in `__atomic_store_n`, register variables, inline-asm constraints, pointer constants, a non-reproducible `fence` encoding), and `exec` accepts long command lines ([13](subsystems/13-toolchain.md#eunuchs-builds-its-own-kernel-kernelbuildmk)).
- **Eunuchs builds its own user space** (self-hosting step 2). `user/build.mk`, run by Eunuchs' `make` in the guest, builds the libc, tcc's runtime (without libgcc) and all 26 programs, tcc included, with tcc; `make selfhost` builds twice and requires identical results, then runs the test suite on the self-built image. Two tcc bugs found on the way (zero-extension of narrowed unsigned values, missing symbol tables without `-g`) are fixed ([13](subsystems/13-toolchain.md#eunuchs-builds-its-own-user-space-userbuildmk-make-selfhost)).
- **The Mac's files in the guest.** A virtio-9p transport and a 9P2000.L client (9pfs) mount the project directory on `/mnt/host` under `make run`: edit on the Mac, build and run on Eunuchs ([06](subsystems/06-filesystems.md#9pfs-host-directories)).
- **A native debugger.** `ptrace` in the kernel (tracing stops on signal delivery, register, FP and memory access, `exec` and breakpoint SIGTRAPs) and `db`, a gdb-like source-level debugger with its own DWARF 4/5 reader, software single-stepping and an RV64GC disassembler ([14](subsystems/14-debugger.md)). A user `ebreak` is now a SIGTRAP instead of freezing the machine in the monitor.
- **A text editor.** `edit`, with a vi personality (operators, text objects, visual mode, registers, macros, ex commands) and an emacs one (kill ring, incremental search, query-replace, `M-x`) ([10](subsystems/10-user-space.md#the-editor-vi-and-emacs)).
- **Remote logins: pseudo-terminals, telnet and SSH.** 16 pty pairs (`/dev/ptmx`, `/dev/ttypN`), `telnetd` and `telnet`, and `sshd`, `ssh` and `ssh-keygen` speaking SSH 2 with curve25519-sha256, ssh-ed25519 and chacha20-poly1305 (libc's own cryptography, checked against the RFC vectors), tested against the Mac's OpenSSH; a kernel random number generator fed by virtio-rng behind `/dev/urandom` and `getrandom` ([10](subsystems/10-user-space.md#ssh-sshd-and-ssh-keygen), [07](subsystems/07-devices-and-tty.md#random-numbers)). Still missing: rekeying, RSA/ECDSA keys, encrypted private keys, port forwarding, `scp`/`sftp`.

| Direction | What it involves | Why |
|---|---|---|
| **User threads** (`clone`, futex, per-thread signal masks, TLS via `tp`) | Many threads per `mm`: per-thread kernel state, an `mm` lock for real, TLB shootdowns for user mappings, thread-directed signals | The single-thread-per-process assumption is everywhere (mm locking, signals, `current_proc`); this is the largest structural change |
| **`exec` through the page cache** | Map program text and data from the file (the page cache and file-backed `mmap` now exist) instead of reading whole programs into `kmalloc` memory; shared text | Removes the 4 MiB program limit, makes `exec` cheap, and is the base for shared libraries |
| **Dynamic linking** (an `ld.so`, a shared libc) | Builds on the page cache and file `mmap` (now there) and on exec through the page cache | Smaller binaries; a more realistic user space |
| **A real filesystem alongside efs** (ext2, read-only first) | A second on-disk filesystem type through the VFS | Read disk images made elsewhere (exchanging files with the Mac is now done by 9pfs) |
| **Networking breadth:** DHCP, a DNS resolver, IPv6 | DHCP and DNS are small user programs on top of UDP; IPv6 is a larger stack addition | Talk to the outside world by name; QEMU's user network provides DHCP and DNS |
| **Per-CPU scheduling and a better scheduler** | Per-CPU run queues with load balancing, priorities and `nice`, maybe CFS-like fairness | Scales beyond a handful of harts; gives interactive priority |
| **Power and time:** tickless idle, the Sstc timer, `CLOCK_MONOTONIC_RAW` | Timer rework | Lower host CPU use while idle (QEMU spins less), finer timing |
| **SMP record/replay** | QEMU limits record/replay to one CPU; an in-kernel deterministic SMP scheduler mode (`smp.deterministic`) could make races replayable | Make SMP races reproducible, which is the hardest class of bug here |
| **Security model** | Capabilities instead of `euid == 0` checks, per-process resource limits, W^X for user `mprotect` | Today's model is root/non-root only |
| **Hardware beyond QEMU virt** | Device-tree-driven drivers, other boards (VisionFive 2), the Sv48 paging mode | Real hardware tests weak memory ordering and the "QEMU only" assumptions noted above |
