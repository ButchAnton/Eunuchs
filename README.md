# Eunuchs

A small Unix-like operating system for 64-bit RISC-V, written in C from scratch and run under QEMU on macOS. It has processes, a journaling filesystem, a shell, job control, SMP and a TCP/IP stack. Above all, it makes its own internals easy to see: almost every subsystem comes with its own way to inspect it while it runs.

```
root@eunuchs:/# ping -c 1 gateway
64 bytes from 10.0.2.2: icmp_seq=1 time=1.749 ms
root@eunuchs:/# profile run stress -j 4 -t 3
profile: stopped, 500 Hz, 6000 samples over 3027 ms on 4 CPUs, 0 dropped
  kernel functions (of busy samples):   self   total
    memset                                16.4%    16.4%
    ...
root@eunuchs:/# ^]
=== Eunuchs debug monitor: console break (Ctrl-]) ===
on cpu0; other CPUs stopped ('cpus', 'cpu <n>')
mon> netstat
```

## Quick start

```bash
brew install qemu riscv64-elf-gcc riscv64-elf-gdb
```

The guest is RISC-V, so the host can be Apple Silicon or Intel. On Intel Macs Homebrew often has no `qemu` bottle; if `qemu-system-riscv64` is missing or breaks after a `brew upgrade`, reinstall the local formula: `brew reinstall local/qemu/qemu`.

```bash
make run
```

Shell wrappers around `make` that pipe its output (such as grc) are fine: the console goes straight to the terminal. Inside, `help` lists the shell's builtins and keys; `Ctrl-]` enters the kernel debug monitor (`help` there too, `c` to continue); `Ctrl-^ X` quits QEMU.

| Target | What it does |
|---|---|
| `make run` | Boot `disk.img` (made the first time, then brought up to date and checked against the build on each `make run`: your files stay) with 4 CPUs, this directory shared on `/mnt/host`, and a NIC (`CPUS=`, `MEM=`, `APPEND="boot options"`, `HOSTDIR=`). QEMU starts the `eboot` boot loader, which loads the kernel from the disk's `boot` partition (`BOOT=direct` loads `build/kernel.elf` instead) |
| `make debug` / `make gdb` | Boot halted, then attach GDB with the `eu-*` helpers |
| `make test` | The whole test scenario, headless (kernel and user tests, crash recovery, SMP stress, shell, networking) |
| `make test-host` | Native tests on the Mac with ASan/UBSan (allocator, printf, TCP over a lossy link, fsck) |
| `make stress` | SMP soak test (`STRESS_SECS=120`) |
| `make ci` | Everything above from a clean build, with a summary |
| `make record` / `make replay` | Record a session, then replay it instruction for instruction |
| `make replay-debug` + `make replay-gdb` | Replay under GDB with reverse execution |
| `make flamegraph` | Profile report and an interactive SVG flamegraph from `profile dump` |
| `make trace-json` | Event trace for ui.perfetto.dev from `trace dump` |
| `make selfhost` | Eunuchs rebuilds its own user space and kernel with tcc, twice; the stages must be identical, and the test suite then runs on the self-built kernel and image |
| `make tcc-kernel` | The kernel compiled by tcc and linked by `kld` on the Mac (`build/tcc-kernel/`) |
| `make fsck` | Check the disk images (every partition) |
| `make gui` | Open `disk.img` (or `IMAGE=…`) in Eudisk, a Mac app to browse, import, export and check its files and install kernels |

## What's inside

- **Hardware:** QEMU `virt` with RV64GC, OpenSBI firmware, the kernel in S-mode; up to 8 harts, virtio block (up to four disks), network and entropy (virtio-rng, feeding `/dev/urandom` and `getrandom`) devices. User programs may use floating point (switched lazily by the kernel, which itself uses none).
- **Memory:** a buddy page allocator and a slab allocator, both with poisoning, redzones, allocation sites and leak reports. Sv39 page tables with a W^X kernel, guard pages under kernel stacks, ASIDs, demand paging and copy-on-write `fork`; a page cache, file-backed `mmap` (shared and private) with `msync`, and swapping to a swap partition with kswapd and direct reclaim, so programs can use more memory than the machine has, swap that can be turned on and off at run time (`swapon`, `swapoff`), and tools to watch it all: a curses `top`, `vmstat`, `free`, `pmap`, `fincore` and `dropcache` (`memhog 128`, which also forks, checks every word of 128 MiB on a 128 MiB machine, through about 69,000 swap-outs and 108,000 swap-ins).
- **Processes:** ELF executables, `fork`/`exec`/`wait`, signals with handlers, process groups and sessions, a TTY line discipline with job control, users and permissions, and Linux system call numbers.
- **Files:** a VFS, *efs* (an on-disk filesystem with a write-ahead log that survives power failures, with symbolic links), devfs, and procfs with a lot of kernel state. Filesystems can be mounted and unmounted at run time (`mount`, `umount`, `df`). The disk image is one GPT disk with four efs partitions: `boot` and `boot.old` (the current and previous kernel), `root` and `home`, plus a swap partition. `disk.img` is made once and then updated in place by `build/tools/eudisk install`, which replaces system files but keeps your files, backs up any system file you changed and leaves your edited configuration files alone (the new one arrives as `FILE.new`); `rm disk.img` for a fresh one. `eudisk` also lists, reads and writes files in an image from the Mac (`eudisk ls -l disk.img:/etc`, `eudisk put notes.txt disk.img:home:/guest/`), checks it, and installs kernels, and `make gui` is the same in a window; and the Mac's project directory appears on `/mnt/host` through virtio-9p (read-write: it *is* your checkout; `make run HOSTDIR=` turns the share off, `HOSTDIR=dir` shares another directory).
- **SMP:** every hart runs threads from a shared run queue; IPIs handle reschedules, TLB shootdowns and stopping the world.
- **Network:** Ethernet, ARP, IPv4, ICMP, UDP and TCP (with retransmission, fast retransmit, reassembly and congestion control), BSD sockets, and `poll`/`select`.
- **User land:** `esh`, a zsh-like shell: functions, arrays, `[[ ]]`, zsh's expansions and job control, with a line editor that does syntax highlighting, history autosuggestions, prefix and incremental history search, and Tab completion with menus ([manual](docs/subsystems/12-shell.md)). Plus about 125 commands including `ps`, `top` (full-screen, on a small curses library of our own), `strace`, `grep`, `sed`, `awk`, `find`, `xargs`, `sort`, `diff`, `tar`, `gzip`, `bc`, `nc`, `ping`, `httpd`, `telnetd` (logins on pseudo-terminals) and `telnet`, `sshd`, `ssh` and `ssh-keygen` (SSH 2 with our own curve25519, Ed25519 and chacha20-poly1305, interoperable with OpenSSH), a pager (`more`/`less`), an on-line manual (`man`, `apropos`, `whatis`) with a page for every command, system call, library function, device and file format, and a text editor that is both `vi` (with ex commands, visual mode, registers and macros) and `emacs` (kill ring, incremental search, `M-x`). Programs are built against a small C library of our own: buffered stdio, `printf` and `scanf` with floating point, `math.h`, `strftime`, `setjmp`, POSIX regular expressions. And Eunuchs can build its own programs: `tcc` (TinyCC) compiles C on the guest, with `tcc -run` for scripts-in-C, and a small `make` rebuilds everything in `/usr/src` ([details](docs/subsystems/13-toolchain.md)). Eunuchs builds itself: the C library, tcc's runtime, every program (tcc included) and the kernel, compiled on Eunuchs by tcc from the shared source tree and linked by `kld` (its own linker for the kernel's linker script), reproduce themselves byte for byte, and the self-built system passes the test suite (`make selfhost`). The image carries its own source tree in `/usr/src/eunuchs`, so it can rebuild itself with no Mac: `cd /usr/src/eunuchs && sh tools/selfhost.sh`. A small boot loader reads the kernel from the disk, so installing a kernel built on Eunuchs is `kinstall -r NEW`, which keeps the previous one in `/boot.old` as the fallback. `db`, a gdb-like debugger built on a new `ptrace`, debugs them at source level from their DWARF: breakpoints, stepping, backtraces, locals and expressions ([details](docs/subsystems/14-debugger.md)).
- **Debugging:** the [debugging guide](docs/DEBUGGING.md) covers the kdb-style monitor, symbolized panics, GDB helpers, the event trace (Perfetto), the sampling profiler (flamegraphs), lockdep, watchdogs, `strace`, packet logs and captures, fault injection, and deterministic replay with reverse debugging.

## Documents

- [docs/README.md](docs/README.md): the documentation index, with reading paths.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the system is put together, subsystem by subsystem, linking to [detailed documents for each subsystem](docs/subsystems/).
- [docs/IMPROVEMENTS.md](docs/IMPROVEMENTS.md): potential improvements, prioritized.
- [docs/DEBUGGING.md](docs/DEBUGGING.md): every debugging facility, and a cookbook for common failures.
- [docs/PLAN.md](docs/PLAN.md): the plan it was built from, phase by phase.
