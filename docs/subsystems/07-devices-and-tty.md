# Device drivers and the terminal

This document covers the hardware-facing half of Eunuchs: the PLIC interrupt router, the 16550 UART and the kernel console, the virtio-mmio transport with its split virtqueues, the virtio block, network and 9P drivers, the goldfish RTC, the console TTY line discipline, and the device files in `/dev`. All drivers target QEMU's `virt` board. The code is small (about 1,600 lines across the files listed below) and deliberately simple: one console TTY, one disk, one NIC, every device interrupt on cpu0.

## Responsibilities and scope

**This subsystem does:**

- Discover nothing on its own: device addresses and IRQ numbers come from `struct platform_info`, which `kernel/core/fdt.c` fills from the device tree. Drivers map their registers with `ioremap` (`kernel/mm/vmm.c`).
- Route external interrupts from the PLIC to registered handlers on the boot hart (`kernel/arch/riscv/plic.c`).
- Drive the UART: polled output, interrupt-driven input (`kernel/drivers/uart16550.c`, `kernel/core/console.c`).
- Split console input between the debug monitor (`Ctrl-]`) and the TTY (`console_rx_char`).
- Implement the console line discipline, termios ioctls and terminal job control (`kernel/drivers/tty.c`).
- Implement the virtio-mmio modern transport, device-status handshake and split virtqueues (`kernel/drivers/virtio.c`).
- Provide block I/O for up to four virtio disks, and the volumes on them: `blk_scan_volumes` reads each disk's GUID partition table, and `blk_rw(volume, ...)` reads and writes a partition (or a whole disk without a table), used by the buffer cache and `/dev`; `blk_disk_rw` reaches whole disks (`kernel/drivers/virtio_blk.c`).
- Provide a request/reply channel to 9P servers, `p9_transact`, for up to four virtio-9p devices (host directories shared by QEMU), used by the 9P filesystem (`kernel/drivers/virtio_9p.c`).
- Provide the `eth0` network interface's transmit function and receive path into `netif_rx` (`kernel/drivers/virtio_net.c`).
- Provide wall-clock time, `rtc_time_ns` (`kernel/drivers/goldfish_rtc.c`).
- Expose `/dev/console`, `/dev/tty`, `/dev/tty0`, `/dev/null`, `/dev/zero`, `/dev/kmsg`, `/dev/disk0`, `/dev/disk1` (whole disks) and `/dev/disk0p1`… (partitions) (`kernel/fs/devfs.c`).

**It does not:**

- Parse the device tree (core, `fdt.c`), handle traps in general (`trap.c`), or implement signals and process groups (`kernel/proc/signal.c`). The TTY only *sends* signals and reads process-group fields.
- Implement any network protocol. The driver hands frames to `netif_rx` (`kernel/net/net.c`) and gets frames through `netif.xmit`; netbufs belong to the network stack (`kernel/net/netbuf.c`). See the network document.
- Cache disk blocks or know about filesystems. `kernel/fs/bcache.c` calls `blk_rw`; see the filesystem document.
- Implement the monitor itself (`kernel/debug/monitor.c`); this document only covers how keystrokes reach it.

## Source map

| File | Lines | Role |
|---|---:|---|
| `kernel/arch/riscv/plic.c` | 118 | PLIC setup, `irq_register`, claim/complete loop (`plic_handle`), `/proc/interrupts` |
| `kernel/include/irq.h` | — | `MAX_IRQS` (64), `irq_handler_t`, `HZ` |
| `kernel/drivers/uart16550.c` | 67 | NS16550A registers: init, polled `uart_putc`, `uart_getc`, RX interrupt enable |
| `kernel/core/console.c` | 84 | Console abstraction over the UART (or SBI before it); UART IRQ handler; `Ctrl-]` to the monitor |
| `kernel/core/printk.c: console_write_locked` | — | Console output serialized with kernel log lines (used by the TTY) |
| `kernel/include/console.h` | — | Console and UART prototypes |
| `kernel/drivers/tty.c` | 1389 | TTYs (the console and the pseudo-terminals' slaves): line discipline, output processing, termios, VMIN/VTIME, window size and size reports, job control, `tty_ops`; pty pairs (`ptmx_ops`, `pts_ops`) |
| `lib/include/uapi/termios.h` | 201 | `struct termios` (Linux layout), every Linux flag, speed and `c_cc` index, ioctl numbers, `struct winsize` |
| `kernel/include/virtio.h` | 94 | Virtqueue/ring structures, `struct virtio_dev`, transport and block API |
| `kernel/drivers/virtio.c` | 254 | virtio-mmio transport, feature negotiation, `virtq_*`, `dma_addr`, `/proc/virtio` |
| `kernel/drivers/virtio_blk.c` | — | virtio-blk: `blk_init`, `blk_disk_rw`, `blk_flush`, completion IRQ, statistics; the GPT scan and volumes (`blk_scan_volumes`, `blk_rw`, `blk_name`, `blk_label`) |
| `kernel/include/gpt_format.h` | — | The GPT layout and CRC32, shared with the boot loader and the host tools |
| `kernel/drivers/virtio_9p.c` | 124 | virtio-9p: `p9_init`, mount tags, `p9_transact`, completion IRQ, `/proc/9p` |
| `kernel/drivers/virtio_net.c` | 123 | virtio-net as `eth0`: RX buffer posting, TX, IRQ |
| `kernel/drivers/virtio_rng.c` | 49 | virtio-rng (entropy source): one 64-byte request at boot, fed to the generator |
| `kernel/core/random.c`, `kernel/include/random.h` | 210 | The random number generator: `random_get`, `random_add`, `random_irq`; `/dev/random`, `/dev/urandom` and `getrandom` |
| `kernel/drivers/goldfish_rtc.c` | 21 | `rtc_time_ns` |
| `kernel/mm/vmm.c: ioremap` | — | Map an MMIO range into the direct map |
| `kernel/fs/devfs.c` | — | `/dev` filesystem: device table, `/dev/tty` redirection, `kmsg`, whole disks and partitions, `ptmx` and the `ttypN` slaves in use |
| `user/lib/pty.c` | — | `posix_openpt`, `grantpt`, `unlockpt`, `ptsname`, `ptsname_r`, `openpty`, `forkpty`, `login_tty` |
| `kernel/core/fdt.c` (match code) | — | Fills `platform.uart`, `.plic`, `.rtc`, `.virtio[]` from `compatible` strings |
| `user/lib/libc.c` | — | The termios API: `tcgetattr`, `tcsetattr`, `cfmakeraw`, the speed functions, `tcdrain`, `tcflush`, `tcflow`, `tcsendbreak`, `tcgetpgrp`/`tcsetpgrp`, `tcgetsid`, `tcgetwinsize`/`tcsetwinsize`, `isatty` |
| `tools/console.py` | — | `make run`'s wrapper: QEMU on a pty, a size report on each Mac window resize |

## Concepts and data structures

### Platform devices and ioremap

`kernel/core/fdt.c` matches device-tree nodes by `compatible`:

| `compatible` | Field in `platform` | Notes |
|---|---|---|
| `ns16550a`, `ns16550` | `uart` | first one only |
| `riscv,plic0`, `sifive,plic-1.0.0` | `plic` | |
| `google,goldfish-rtc` | `rtc` | |
| `virtio,mmio` | `virtio[]`, `nvirtio` | up to `MAX_VIRTIO` = 8 slots, in device-tree order |

Each is a `struct mmio_dev { base, size, irq }` (`kernel/include/platform.h`). The IRQ is the first cell of the node's `interrupts` property.

`ioremap(pa, size)` (`kernel/mm/vmm.c`) records the page-aligned range in a fixed table of `MAX_IOREMAP` = 32 entries and returns `__va(pa)`: MMIO lives in the same direct-map window as RAM (`KERNEL_BASE + pa`). Before `vm_init`, the early boot page table already covers low physical memory, so the range is only recorded; `vm_init` maps every recorded range read-write. After `vm_init`, `ioremap` maps immediately with `vm_map`. A repeated call with the same page-aligned start and a size that fits returns at once, so drivers may call it repeatedly (`virtio_print` does). Exceeding 32 regions panics (`"ioremap: too many regions"`). Touching an unmapped MMIO address faults, and `vm_fault_hint` explains it as `"unmapped physical address: MMIO region not ioremap()ed?"`.

### DMA addresses

`dma_addr(va)` (`kernel/drivers/virtio.c`) converts a kernel virtual address to the physical address the device should use:

- Addresses in `[KERNEL_BASE, KERNEL_BASE + mem_base + mem_size)` (the direct map, which includes the kernel image, slab and page allocations) are converted with `__pa`.
- Anything else (in practice the kernel-stack area at `0xffffffe800000000`) is looked up with `vm_translate(kernel_pagetable, ...)`. An unmapped address panics with `"dma_addr: %p is not mapped"`.

There is no IOMMU, bounce buffering or cache maintenance (QEMU's DMA is coherent). The translated address is only valid for the page containing `va`: a buffer outside the direct map must not cross a page, because consecutive virtual pages of a kernel stack need not be physically adjacent. `blk_rw` enforces this with a panic (below). Direct-map buffers may span pages because the direct map is physically contiguous.

### PLIC interrupt table

`kernel/arch/riscv/plic.c` keeps a static `struct irq_desc irqs[MAX_IRQS]` (64 entries):

| Field | Meaning |
|---|---|
| `name` | Shown in `irq` / `/proc/interrupts` |
| `handler`, `arg` | Called as `handler(arg)` from `plic_handle` |
| `count` | Number of claims dispatched to this handler |
| `time` | `rdtime` ticks spent inside the handler |

Plus a global `spurious` counter (claims with no handler) and `plic_ctx = 2 * platform.boot_hart + 1`, the boot hart's S-mode context on QEMU's PLIC layout. Register offsets used: priority `4*irq`, enable `0x2000 + 0x80*ctx`, threshold `0x200000 + 0x1000*ctx`, claim/complete `0x200004 + 0x1000*ctx`. Only three pages are mapped: the priority page, the page with this context's enable bits, and the page with its threshold/claim registers. Every registered source gets priority 1; the threshold is 0.

### Virtio device and virtqueue

`struct virtio_dev` (`kernel/include/virtio.h`):

| Field | Meaning |
|---|---|
| `slot` | Index into `platform.virtio[]` |
| `regs` | Kernel VA of the MMIO register block (one page is mapped) |
| `irq` | PLIC source number |
| `device_id` | `VIRTIO_DEV_NET` (1) or `VIRTIO_DEV_BLOCK` (2) |
| `features` | Negotiated feature bits (offered & wanted, always including `VIRTIO_F_VERSION_1`, bit 32) |

The MMIO registers used (`kernel/drivers/virtio.c`, virtio 1.2 section 4.2.2):

| Offset | Register | Use |
|---|---|---|
| `0x000` | MagicValue | must be `0x74726976` ("virt") |
| `0x004` | Version | must be 2 (modern); 1 means legacy and is rejected |
| `0x008` | DeviceID | 0 = empty slot |
| `0x010`/`0x014` | DeviceFeatures / Sel | read both 32-bit halves |
| `0x020`/`0x024` | DriverFeatures / Sel | write both halves |
| `0x030`–`0x044` | QueueSel, QueueNumMax, QueueNum, QueueReady | queue setup |
| `0x050` | QueueNotify | the "kick" |
| `0x060`/`0x064` | InterruptStatus / InterruptACK | read then write back the same bits |
| `0x070` | Status | device-status handshake |
| `0x080`–`0x0a4` | QueueDesc/Driver(avail)/Device(used) Low/High | ring physical addresses |
| `0x100` | Config space | device-specific (`virtio_config_read32`) |

`struct virtqueue`:

| Field | Meaning |
|---|---|
| `index`, `num` | Queue number on the device; ring size (≤ 128) |
| `desc` | Descriptor table, `num` × 16 bytes |
| `avail` | Driver ring: `flags`, `idx`, `ring[num]` (volatile) |
| `used` | Device ring: `flags`, `idx`, `ring[num]` of `{id, len}` (volatile) |
| `free_head`, `nfree` | Head and length of the free-descriptor list, linked through `desc[i].next` |
| `last_used` | Next used-ring index the driver has not consumed yet (free-running u16) |
| `cookies` | `void *[num]`, indexed by a chain's head descriptor; the request object returned on completion |
| `lock` | Spinlock `"virtqueue"` protecting all of the above |
| `free_wq` | Wait queue `"virtq-desc"`: woken whenever descriptors are returned |
| `submitted`, `completed` | Counters; their difference is the number in flight |

#### Ring memory layout

`virtq_init` puts the whole queue in **one zeroed page** and caps `num` at 128 so it fits:

```
page + 0                         desc[num]           16 * num bytes
page + 16*num                    avail               flags(2) idx(2) ring(2*num) used_event(2)
page + ALIGN_UP(16*num + 6 + 2*num, 64)
                                 used                flags(2) idx(2) ring(8*num) avail_event(2)
```

For `num` = 128: descriptors 0–2047, avail 2048–2309, used from 2368 to 3397, all inside 4096 bytes. For `num` = 64 the used ring starts at 1216.

Invariants:

- Initially every descriptor is free and `desc[i].next = i + 1` (the last one's `next` is out of range but is never followed, because `nfree` bounds every walk).
- `avail->idx` and `last_used` are free-running 16-bit counters; ring slots are `idx % num`. This is only correct when `num` divides 65536, i.e. is a power of two. The callers request 64 and the code caps at 128 and at QueueNumMax, which keeps it a power of two as long as the device's maximum is one (virtio requires that for split queues).
- A chain occupies `n` descriptors linked by `VIRTQ_DESC_F_NEXT`; the head index identifies it in both the avail and used rings and in `cookies[]`.
- `cookies[head]` is non-NULL exactly while the chain is owned by the device. A completion whose cookie is NULL is logged (`"virtqueue %u: completion for descriptor %u with no request"`).

`struct virtio_buf { addr (physical), len, device_writes }` describes one segment of a chain for `virtq_add`.

### Block request

`struct blk_req` (`kernel/drivers/virtio_blk.c`), allocated per request with `kzalloc`:

| Field | Meaning |
|---|---|
| `hdr.type` | `VIRTIO_BLK_T_IN` (0, read), `VIRTIO_BLK_T_OUT` (1, write) or `VIRTIO_BLK_T_FLUSH` (4) |
| `hdr.reserved`, `hdr.sector` | Request header the device reads (16 bytes); sector is in 512-byte units |
| `status` | One byte the device writes; initialized to `0xff`, `VIRTIO_BLK_S_OK` = 0 |
| `done` | Set by the IRQ handler; the submitter sleeps until it is true |
| `start` | `rdtime` at submission, for latency statistics |

Each request is a three-descriptor chain:

```
desc[h]   -> &r->hdr     16 bytes    device reads
desc[h+.] -> buf         len bytes   device writes for a read, reads for a write
desc[h+.] -> &r->status  1 byte      device writes
```

A flush has no data segment: it is a two-descriptor chain, header and status.

With the 64-descriptor queue that `blk_init` asks for, at most 21 requests can be in flight.

Driver state is one `struct disk` per disk in `disks[MAX_DISKS]` (`MAX_DISKS` = 4, `kernel/include/virtio.h`), `ndisks` of them in use. Each has its own `dev`, `vq`, `readonly` (from `VIRTIO_BLK_F_RO`, bit 5), `flush` (from `VIRTIO_BLK_F_FLUSH`, bit 9: the device has a write cache to flush), `capacity` (sectors, from config offset 0 as two 32-bit reads), wait queue `done_wq` (`"blk-io"`), and counters `n_reads`, `n_writes`, `n_flushes`, `sectors_read`, `sectors_written`, `n_errors`, `busy_ticks`, `max_latency`, `total_latency`. A disk is named by its index ("disk0", "disk1", ...): the order in which `blk_init` found it.

### Network driver state

`kernel/drivers/virtio_net.c` has two queues: `rxq` (queue 0, `RX_BUFFERS` = 64 descriptors) and `txq` (queue 1, 64 descriptors), plus the `struct netif eth0` it registers (`name "eth0"`, `has_mac`, `up`, `mtu = ETH_MTU` = 1500), `rx_posted` (receive buffers the device holds, updated atomically) and two counters, `rx_refill_failures` and `tx_queue_full`.

Each packet carries a 12-byte virtio-net header (`VNET_HDR_LEN`: `struct virtio_net_hdr` including `num_buffers`, which is always present with `VIRTIO_F_VERSION_1`). Netbufs (`kernel/include/net.h`) are `NB_SIZE` = 2048 bytes with `NB_HEADROOM` = 128. A receive buffer is laid out so that, after the header is stripped, the Ethernet frame starts exactly at `head + NB_HEADROOM`, the same place `nb_alloc` puts data:

```
head                head+116        head+128                          head+2048
|  unused headroom  | virtio hdr 12 | Ethernet frame ...               |
                    ^ descriptor addr, length 2048 - 116 = 1932 bytes
```

Only `VIRTIO_NET_F_MAC` (bit 5) is requested; with no `MRG_RXBUF`, every frame (at most 1514 + 12 bytes) must fit in one buffer, which 1932 bytes does.

### The TTY

A `struct tty` (`kernel/drivers/tty.c`) is the console's (`console_tty`) or a pseudo-terminal's slave side (`ptys[n].tty`):

| Field | Meaning |
|---|---|
| `lock` | Spinlock `"tty"` |
| `t` | Current `struct termios` |
| `line[LINE_MAX + 1]`, `line_len` | Canonical-mode line being edited (`LINE_MAX` = 1023) |
| `q[QUEUE]`, `qhead`, `qtail` | Readable input ring of 2048 16-bit entries: a byte; the marker `Q_EOF` (0x100) where `VEOF` ended a line; or `Q_DELIM` (0x200) OR'd with a `VEOL`/`VEOL2` byte that ended one. Free-running u32 indexes |
| `delims` | Entries in `q` that end a canonical read (`'\n'`, `Q_EOF`, `Q_DELIM`); kept exact by `q_push`/`q_pop` in every mode |
| `rwait`, `owait` | Wait queues: readers (woken on input and termios changes); writers waiting for `^Q` |
| `stopped`, `lnext` | Output stopped by `VSTOP`; the next character is literal (`VLNEXT`) |
| `column`, `canon_column` | The output column (for tab erasing), and where the line being edited started |
| `rep[16]`, `rep_len` | A size report being recognized (below) |
| `sid`, `pgrp` | Session and foreground process group |
| `ws` | `struct winsize`, 24 × 80 until the terminal or `TIOCSWINSZ` says otherwise |
| `in`, `out`, `dropped`, `sigs`, `resizes` | Counters for `tty` / `/proc/tty` |
| `pty`, `hungup` | The pair it belongs to (NULL: the console); the master was closed |

Every function of the line discipline takes the `struct tty`; a file's is `ftty(f)`: `f->priv` for a pty slave or a `/dev/tty` open (set at open), else the console. Output that has been processed goes through `tty_emit`: to the UART (`console_write_raw_locked`) for the console, or into the pair's `out` ring for a pty.

Two-stage input buffering in canonical mode: characters accumulate in `line` while being edited, and are copied to `q` (`commit_line`) when the line ends. In raw mode characters go straight to `q`. Readers only take from `q`.

`struct termios` (`lib/include/uapi/termios.h`) uses the Linux layout, flag values, `c_cc` indexes (`NCCS` = 19) and ioctl numbers, and defines every Linux flag and speed. The defaults (`tty_defaults`, also what `stty sane` sets) are `c_iflag` = `BRKINT ICRNL IXON IMAXBEL IUTF8`, `c_oflag` = `OPOST ONLCR`, `c_cflag` = `B115200 CS8 CREAD HUPCL CLOCAL`, `c_lflag` = `ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN`, and the control characters `^C ^\ DEL ^U ^D`, `VMIN` 1, `VTIME` 0, `^Q ^S ^Z ^R ^O ^W ^V` (`VEOL`, `VEOL2`, `VSWTC` disabled: 0 is `_POSIX_VDISABLE`). Speed, character size, parity, the delay fields and `CREAD` are kept but change nothing on QEMU's UART; `IXOFF`, `XCASE`, `ECHOPRT` and `PENDIN` do nothing.

## How it works

### Boot order

From `kernel/core/main.c: kmain` and `kinit`:

1. `fdt_parse` fills `platform`; `console_init` calls `uart_init` if a UART was found. Before that, `console_putc` goes through `sbi_console_putchar`.
2. `vm_init` maps every range `ioremap`ped so far (the UART at least).
3. `plic_init` maps the PLIC, sets this context's threshold to 0 and sets `SIE_SEIE` in `sie`.
4. `tty_init` loads the default termios.
5. `console_enable_irq` registers `uart_irq` for `platform.uart.irq` and enables the UART's receive interrupt. From here on, keystrokes reach the TTY. `tty_query_size` then asks the terminal its size (see [Window size](#window-size)).
6. `kinit` (first kernel thread) calls `blk_init`, which returns the number of disks found (`kinit` panics if it is 0: `"no disk: the root filesystem lives on a virtio block device ..."`), then `p9_init` (every virtio-9p device; none is fine), then `vfs_init` (mounts `/`, `/home`, devfs on `/dev`, procfs, and each 9P share on `/mnt/<tag>`), then `net_init`, which calls `virtio_net_init`.
7. `proc_spawn` opens `/dev/console` three times for fds 0–2 of `init`, makes it a session leader and calls `tty_set_ctty`, giving it the console as controlling terminal and its group as the foreground group.

The RTC has no initialization; `rtc_time_ns` maps its page on first use.

### Interrupt flow: PLIC to handler

```
device raises line --> PLIC (priority 1 > threshold 0, enabled for ctx 2*boot_hart+1)
   --> S-mode external interrupt on cpu0 (scause = IRQ_S_EXT)
   --> trapentry.S --> trap.c: handle_interrupt
         irq_count[code]++, irq_depth++, irq_tf = tf, trace irq_entry
   --> plic.c: plic_handle
         loop: irq = *claim; if 0 break
               c->last_irq = irq
               irqs[irq].count++; handler(arg); irqs[irq].time += elapsed
               (or spurious++ if no handler)
               *claim = irq          /* complete */
   --> trace irq_exit; maybe preempt_schedule() if need_resched and the
       interrupted code had interrupts enabled
```

Details:

- Only the boot hart's S-mode context has any source enabled, so device interrupts are taken only on cpu0 (the boot hart becomes cpu0). Other CPUs never claim. A handler therefore never runs concurrently with itself.
- Hardware clears `sstatus.SIE` on trap entry and `handle_interrupt` does not re-enable it: handlers run with interrupts off and must not sleep. They may take spinlocks (with `irqsave`), allocate with `kmalloc`, and call `wake_up`.
- `plic_handle` keeps claiming until the claim register reads 0, so several pending sources are handled in one trap.
- `irq_register(irq, name, handler, arg)` fails (returns -1 and logs `"irq_register(%u, %s) failed"`) if the PLIC was not initialized, `irq` is 0 or ≥ 64, or the source already has a handler. There is no sharing and no unregistering.

### Console output

`console_putc` (`kernel/core/console.c`) turns `\n` into `\r\n` unconditionally and writes through `uart_putc`, which busy-waits on `LSR_THRE` and writes `THR`. Output is fully synchronous and works with interrupts off, which printk and panic rely on. `console_write_locked` (`kernel/core/printk.c`) wraps `console_write` in `log_lock` (with interrupts off) unless a panic is in progress, so user output and kernel log lines do not interleave mid-line. TTY output goes through `console_write_raw_locked`, the same without the `\r` (the line discipline's `ONLCR` adds it).

`uart_init` disables UART interrupts, sets divisor 3 (38400 baud; QEMU ignores it), 8N1, and enables and clears the FIFOs with a receive trigger level of 14 bytes (`FCR` 0xc7); fewer bytes interrupt through the character timeout. At the default level of 1, QEMU hands over one byte per interrupt, so on a busy host the bytes of an escape sequence could arrive further apart than curses' `ESCDELAY` and read as a lone Esc. `uart_enable_rx_irq` sets `MCR.OUT2` and `IER_RX`.

### Console input: monitor vs. TTY

```
UART RX --> PLIC --> plic_handle --> console.c: uart_irq
              while ((c = uart_getc()) >= 0) console_rx_char(c)
                 c == 0x1d (Ctrl-])  --> monitor_enter("console break (Ctrl-])", irq_tf, true)
                 otherwise           --> tty_input(c)
```

- `Ctrl-]` (`BREAK_CHAR` = 0x1d) is checked before the line discipline, in every termios mode. A user program can never read byte 0x1d.
- The monitor runs inside the UART interrupt handler, on cpu0, with interrupts off and the other CPUs stopped. It reads keys with `console_getc`, which polls `uart_getc` and sleeps about 10 ms between polls with `cpu_wait_ticks` (a `wfi` with only the timer interrupt enabled), so it does not depend on the UART interrupt. It has its own line editor (`monitor.c: readline`: DEL/`^H`, `^U`, `^C`, arrow-key history) and ignores termios.
- When the monitor returns (`c`), `uart_irq` continues draining the FIFO into the TTY, and `plic_handle` then completes the UART claim.
- Monitor entries that happen before `plic_init` (boot option `break`, early panics) use the same polling `console_getc`; without a UART it falls back to `sbi_console_getchar`.

### TTY input: `tty_input`

Called for each character from the UART interrupt. First the **size report parser** (`report_step`) looks at it: the terminal's answer to `ESC [ 18 t`, `ESC [ 8 ; rows ; cols t`, is taken out of the input and applied like `TIOCSWINSZ` (`apply_report` → `set_size`). To leave a lone Esc key alone, characters are held in `rep` only once they are past `ESC [ 8 ;`, which no key sends; anything else is released to the line discipline as it comes, and a shorter prefix still held when the burst of input ends is released by `tty_input_end`, which `uart_irq` calls after draining the FIFO. Each number is limited to 4 digits.

Then `process_char`, with `tty->lock` held, in this order:

1. `in++`; `ISTRIP` clears bit 7.
2. After `VLNEXT`, the character is taken literally (skips everything below but the line or queue).
3. CR and NL: `IGNCR` drops CR, `ICRNL` reads CR as NL, `INLCR` NL as CR.
4. **Flow control** (`IXON`): `VSTOP` stops output, `VSTART` (or any character with `IXANY`) starts it and wakes `owait`.
5. **Signals** (`ISIG`): `VINTR` → SIGINT, `VQUIT` → SIGQUIT, `VSUSP` → SIGTSTP. Unless `NOFLSH`, pending input is flushed (`flush_input`); stopped output starts again. The character is echoed (`^C`) with a newline.
6. **`IEXTEN`**: `VLNEXT` echoes `^` and backspace and sets `lnext`; `VDISCARD` toggles `FLUSHO` (output is thrown away). Any other character clears `FLUSHO` first (as System V's line discipline does), so a stray `^O` can't silence the terminal, prompts included, until a second `^O`.
7. **Canonical mode** (`ICANON`):
   - `VERASE` or `'\b'`: `erase_one`. With `ECHOE`, the character is rubbed out on the screen: its display width (with `IUTF8`, a whole UTF-8 sequence; `^X` takes two columns), worked out by replaying the line from `canon_column`, so a tab rubs out exactly the columns it took.
   - `VKILL`: `kill_line`: with `ECHOKE` each character is rubbed out; else, with `ECHOK`, the kill character and a newline are echoed.
   - `VWERASE`: the last word. `VREPRINT`: the line again on a new line.
   - `VEOF`: `commit_line(Q_EOF)`; not echoed.
   - `'\n'`, `VEOL`, `VEOL2`: echoed (NL with `ECHONL` even without `ECHO`), then `commit_line`, the delimiter included.
   - `commit_line` is all or nothing: if the line and its delimiter don't fit in `q`, the line is dropped (and counted), so a line is never committed without its end.
   - Any other character: appended to `line` and echoed; at 1023 characters it is dropped, with a bell if `IMAXBEL`.
8. **Raw mode**: pushed to `q` (or counted in `dropped` when full) and echoed.
9. After unlocking (`after_input`): a signal recognized is counted, traced (`tty_signal`) and sent to the foreground group; a size change sends SIGWINCH to it; `rwait` is woken.

Echo (`echo_char`): nothing unless `ECHO`, except NL with `ECHONL`. With `ECHOCTL`, control characters other than NL and tab print as `^X`, DEL as `^?`. Echo goes through output processing and is written synchronously from the interrupt handler, but not while `FLUSHO` is set.

### Window size

A serial line can't report its size, so (besides `TIOCSWINSZ`):

- `tty_query_size` (`kmain`, right after `console_enable_irq`) writes `ESC [ 18 t` unless `term=dumb`. xterm and its followers answer with the report above.
- `tools/console.py`, which `make run` puts between the Mac's terminal and QEMU, sends a report each time the Mac's window is resized.
- The shell asks the cursor position at each prompt and sets `TIOCSWINSZ` from it ([12-shell.md](12-shell.md)); `resize` does the same on demand.

`set_size` returns the foreground group when the size really changed, and SIGWINCH goes to it. The shell's line editor redraws; curses programs get `KEY_RESIZE`.

### TTY read: `tty_read`

1. **Job control** (`job_control(tty, SIGTTIN)`): if the caller's process has this TTY as controlling terminal, a foreground group is set and the caller is not in it, then: if SIGTTIN is ignored or blocked, return `-EIO`; otherwise send SIGTTIN to the caller's group and return `-ERESTARTSYS` (the read restarts after `SIGCONT`).
2. Canonical mode, or `O_NONBLOCK`: wait (or `-EAGAIN`) until `readable()` — `delims > 0` in canonical mode, `q` non-empty otherwise.
3. Non-canonical mode, POSIX's four cases with `MIN` = `VMIN` and `TIME` = `VTIME` tenths of a second (deadlines in `rdtime` ticks, waits with `wait_event_interruptible_until`, which returns 0, -4 on a signal, 1 at the deadline):
   - `MIN` 0, `TIME` 0: return at once with whatever is queued;
   - `MIN` 0, `TIME` > 0: wait up to `TIME` for any input;
   - `MIN` > 0: wait for the first byte, then until `MIN` are queued; with `TIME` > 0, stop when `TIME` passes without a new byte.
4. Under the lock, pop entries into a 256-byte stack buffer, up to `min(n, 256)` bytes: canonical mode stops after a delimiter (included) or at a `Q_EOF` marker (consumed; with nothing before it, end of file); raw mode returns whatever is queued, skipping `Q_EOF` markers left from canonical input.
5. Copy to the caller; `-EFAULT` on a bad pointer.

### TTY write: `tty_write`

With `TOSTOP`, a background writer gets SIGTTOU (`job_control`). While output is stopped (`^S`), writers sleep on `owait`. Each 128-byte chunk is run through `opost` under the lock: with `OPOST`, `ONLCR` (NL → CR NL), `OCRNL`, `ONOCR`, `ONLRET`, `OLCUC` and `TAB3` (tabs to spaces), tracking `column`. Unless `FLUSHO`, the result goes out with `console_write_raw_locked` (no `\r` added: `console_putc` adds one before `\n` only for kernel messages). Output is synchronous; a fault after some bytes returns the count written so far.

### termios and other ioctls: `tty_ioctl`

| Request | Behavior |
|---|---|
| `TCGETS` | Copy `tty->t` out |
| `TCSETS`, `TCSETSW`, `TCSETSF` | SIGTTOU check for background callers (allowed if they ignore or block it). Copy in; `TCSETSF` flushes input first. Leaving canonical mode with a partly edited line moves it into `q`; turning `IXON` off starts stopped output. Wake readers. (The work is `tty_set_modes`, which the kernel tests call directly.) |
| `TCSBRK` | 0 (output is never queued; no break on a virtual line) |
| `TCXONC` | `TCOOFF`/`TCOON` stop or start output; `TCIOFF`/`TCION` send `VSTOP`/`VSTART` |
| `TCFLSH` | Flush input |
| `TIOCOUTQ` | 0 |
| `TIOCSTI` | Root only: `tty_input` + `tty_input_end` on one byte |
| `TIOCGPGRP`, `TIOCSPGRP` | The foreground group; setting needs this TTY as the caller's controlling terminal in the TTY's session, and a live group of that session (`EINVAL`, `ESRCH`, `EPERM` otherwise). |
| `TIOCGSID` | The session |
| `TIOCSCTTY` | Caller must be a session leader without another controlling terminal, else `-EPERM`. A terminal that is another live session's is refused unless root passes 1 (init does, for logins), which takes it from that session. |
| `TIOCNOTTY` | Clear the caller's controlling terminal if it is this TTY |
| `TIOCGWINSZ`, `TIOCSWINSZ` | The size; setting a new one sends SIGWINCH to the foreground group |
| `FIONREAD` | Bytes in `q` (committed input; not the line being edited) |
| other | `-ENOTTY` |

User space (`user/lib/libc.c`) maps `tcsetattr` (`TCSANOW`/`TCSADRAIN`/`TCSAFLUSH` → `TCSETS`/`TCSETSW`/`TCSETSF`), `tcdrain`/`tcsendbreak` (`TCSBRK`), `tcflow` (`TCXONC`), `tcflush` (`TCFLSH`), `tcgetsid`, `tcgetwinsize`/`tcsetwinsize`, and the speed functions (`cfgetospeed`, `cfsetspeed`, ...) on `c_cflag`; `cfmakeraw` is Linux's.

`tty_poll` registers both wait queues and reports `POLLIN` when `readable()`, and `POLLOUT` unless output is stopped.

### Controlling terminal and sessions

- `tty_set_ctty(p)` (called by `proc_spawn` for kernel-spawned processes such as init) sets `p->ctty` and makes `p`'s session and group the TTY's.
- `fork` copies `ctty` (`signal_fork`); `setsid` clears it (`do_setsid`). Only `TIOCSCTTY` or `tty_set_ctty` set it again. Opening `/dev/console` does not make it the controlling terminal; `O_NOCTTY` is defined but unused.
- When a session leader that has a controlling terminal exits (`proc_exit` → `tty_session_exit`), the TTY's foreground group gets `SIGHUP` and `SIGCONT`, the TTY's session and group are cleared, and every process of the session loses its `ctty`, so the next login's leader can take the terminal with `TIOCSCTTY`.
- The shell (`esh`) uses `tcsetpgrp` (`TIOCSPGRP`) to move jobs to the foreground. After a job that stopped or was killed by a signal it restores its saved modes (`TCSETSW`); after one that exited it keeps the terminal's settings as its own, so `stty` changes last (as in bash). While you edit a command line it puts the TTY in raw mode and reads keys with `ppoll` timeouts to tell a lone Escape from an escape sequence ([12-shell.md](12-shell.md#the-line-editor)).

### Pseudo-terminals

`struct pty` (16 of them, `ptys[NPTY]`, static) holds the slave's `struct tty` plus: `n`; `used`, `master` (open), `locked`; `slaves` (open slave files) and `slave_opened`; `out[4096]` with `ohead`/`otail`, what the slave prints, for the master to read; and wait queues `mread` (master readers), `mwrite` (master writers waiting for the slave's input to drain) and `swrite` (slave writers waiting for room in `out`). `pty_lock` guards allocation and the open counts; the rest is under the slave tty's lock.

- **`/dev/ptmx`** (`ptmx_ops`): `ptm_open` takes the first unused pair, resets it (`pty_reset`: `stty sane` settings, 24 × 80, empty queues, locked) and puts its tty in `f->priv`; `EAGAIN` if all 16 are in use.
- **Master read** (`ptm_read`): waits for `out` to have bytes, takes up to 512 and wakes `swrite`. Once a slave has been opened and every slave file is closed, with `out` empty it returns `-EIO`: the session is over.
- **Master write** (`ptm_write`): each byte goes through `tty_input_on(tty, c)`, the same input path as a key on the console (signals, echo, canonical editing), except that size reports are only recognised on the console. It waits on `mwrite` while more than `QUEUE - 256` entries are queued (`tty_read` wakes it).
- **Slave write** (`tty_write`): waits on `swrite` until `out` has room for a whole processed chunk (1 KiB), then `tty_emit`s into `out` and wakes `mread` (`tty_kick`). Echo that does not fit is dropped (`dropped`).
- **Master ioctls** (`ptm_ioctl`): `TIOCGPTN`, `TIOCSPTLCK`, `FIONREAD` (bytes in `out`); `TCGETS`, `TIOCGWINSZ` and `TIOCSWINSZ` act on the slave (`SIGWINCH` to its foreground group).
- **`/dev/ttypN`** (`pts_ops`; devfs keeps `N` in `ip->u.data[0]`): `pts_open` fails with `EIO` unless the pair is in use, its master open and unlocked; it counts the open in `slaves`. `/dev/tty` on a pty counts too (`tty_open_ctty`). `tty_close` decrements; the last close wakes `mread`.
- **Hangup** (`ptm_close`): sets `hungup` and clears the tty's session and group; sends `SIGHUP` and `SIGCONT` to the old foreground group and `SIGHUP` to the session leader's group; wakes the slave's readers and writers. Slave reads then return 0 (`readable` is true when hung up) and writes `-EIO`.
- **Release**: when neither side is open, `pty_release` clears `ctty` in every process that still had the pair as its controlling terminal (so the pair's next user does not inherit them) and marks it unused; its `/dev/ttypN` disappears.

Lock order: `pty_lock` → a tty lock, and `pty_lock` → `proc_lock` (`pty_release`). Wake-ups happen after the tty lock is dropped.

### virtio-mmio initialization handshake: `virtio_find`

`virtio_find(id, want, dev)` is `virtio_find_from(0, id, want, dev)`. `virtio_find_from(from, ...)` starts the scan at slot `from` and records the slot it used in `dev->slot`, so a driver can find several devices of one type by calling it again from `dev->slot + 1`. For each slot `i` from `from` in `platform.virtio[]`:

1. `ioremap` one page and check MagicValue and DeviceID; skip slots that do not match.
2. If Version ≠ 2, log `"virtio%d: legacy (version %u) interface; run QEMU with -global virtio-mmio.force-legacy=false"` and return -1 (the Makefile passes that option).
3. Status ← 0 (reset), then `ACKNOWLEDGE` (1), then `ACKNOWLEDGE | DRIVER` (2).
4. Read the 64 offered feature bits (two 32-bit halves through DeviceFeaturesSel). Negotiated = offered & (want | `VIRTIO_F_VERSION_1`). If `VERSION_1` is missing: status ← `FAILED` (128), error.
5. Write the negotiated bits (two halves), set `FEATURES_OK` (8), read Status back; if the device cleared `FEATURES_OK`, status ← `FAILED`, error `"device rejected features"`.
6. Fill `*dev` and log `"virtio%d: %s device at %#lx irq %u, features %#lx"`.

The driver then calls `virtq_init` for each queue, `irq_register`, and finally `virtio_ready`, which ORs in `DRIVER_OK` (4). The device is not notified before `DRIVER_OK`.

`virtq_init(dev, q, index, num)`:

1. Select the queue; fail if it is already ready or QueueNumMax is 0.
2. `num = min(num, QueueNumMax, 128)`.
3. Allocate one zeroed page for the three rings (layout above), and `cookies` with `kzalloc`.
4. Link all descriptors into the free list; init `lock` and `free_wq`.
5. Write QueueNum, the three physical addresses (`__pa`; the page is in the direct map), and QueueReady ← 1.

### Descriptor management: `virtq_add`, `virtq_kick`, `virtq_get`

`virtq_add(q, bufs, n, cookie)` (under `q->lock`, interrupts off):

1. If fewer than `n` descriptors are free, return -1. Callers either sleep on `free_wq` and retry (block) or reclaim and retry once (net TX).
2. Take `n` descriptors from the free list, filling `addr`, `len`, and flags (`VIRTQ_DESC_F_WRITE` for device-writable segments, `VIRTQ_DESC_F_NEXT` on all but the last). The `next` links already present in the free list become the chain links, so no relinking is needed.
3. `free_head` ← the old `next` of the last chain descriptor; `nfree -= n`; `cookies[head] = cookie`.
4. Write `head` into `avail->ring[avail->idx % num]`, then a full fence (`__sync_synchronize`), then `avail->idx++`, so the device never sees the new index before the ring entry and descriptors.

`virtq_kick` issues a fence and writes the queue index to QueueNotify. It is separate from `virtq_add` so several chains can be added per notification (`refill_rx` does this for RX refills). The driver never checks `used->flags` (notification suppression) and does not negotiate `EVENT_IDX`; it always kicks.

`virtq_get(q, &len)` (under `q->lock`):

1. Read `used->idx` (a volatile load); if it equals `last_used`, return NULL.
2. Fence (`__sync_synchronize`), so the read of the ring entry cannot pass the read of the index: the device writes the entry before it bumps the index. Then read `used->ring[last_used % num]` (`id` = head, `len` = bytes the device wrote), `last_used++`.
3. Take and clear `cookies[id]`.
4. Walk the chain by `VIRTQ_DESC_F_NEXT` to count its descriptors, link the tail to the old `free_head`, make `id` the new `free_head`, `nfree += count`.
5. Unlock, `wake_up(&q->free_wq)`, return the cookie.

`virtio_ack_irq` reads InterruptStatus and writes the same value to InterruptACK; drivers call it first in their handler. Bit 1 (configuration change) is acknowledged but not acted on.

### Block I/O request lifecycle

`blk_init` loops until `MAX_DISKS` disks are found or `virtio_find_from(slot, VIRTIO_DEV_BLOCK, VIRTIO_BLK_F_RO | VIRTIO_BLK_F_FLUSH)` fails. For each device: read `capacity` from config bytes 0–7, `virtq_init(…, 0, 64)` (on failure, log it and skip the device), initialize its `done_wq`, register `blk_irq` with the `struct disk` as its argument, `DRIVER_OK`, log `"disk%d: %lu MiB (%lu sectors)%s, queue of %u descriptors"`. It returns the number of disks; with none it logs `no virtio block device`.

Disk numbers follow the order of the virtio-mmio slots in the device tree, which need not match the order of the `-drive` options on the QEMU command line. That is one reason the filesystem finds its volumes by GPT partition name or efs label rather than by number ([06](06-filesystems.md#boot-and-mounting)).

`blk_disk_rw(disk, sector, buf, len, write)`, called in thread context (it sleeps), works on `d = &disks[disk]`; every queue, wait queue and counter below is that disk's:

```
blk_disk_rw (any CPU, thread)                    blk_irq (cpu0, interrupt)
-----------------------------------------------  ---------------------------------
check disk < ndisks (-ENODEV), len % 512 and range
  (-EINVAL), write to read-only disk (-EROFS),
  page crossing outside the direct map (panic)
r = kzalloc(blk_req); hdr, status = 0xff
bufs = { hdr: dev reads, buf: dev writes iff
         read, status: dev writes }
r->start = rdtime; trace blk_submit
wait_event(vq.free_wq, virtq_add(...) == 0)
virtq_kick
wait_event(done_wq, r->done)  -- sleeps -->      virtio_ack_irq
                                                 while (r = virtq_get(&vq)):
                                                   latency stats; trace blk_done
                                                   r->done = true
                                                 wake_up(done_wq) if any completed
<-- woken; r->done is true
err = status == OK ? 0 : -EIO (logs "disk%d %s error at sector %lu (status %u)")
update counters, busy_ticks; kfree(r)
return err
```

Notes:

- Both waits are uninterruptible (`wait_event`), so a thread doing disk I/O cannot be killed until the device answers. `wait_what` is `"disk I/O"` during the second wait.
- Every completion wakes all threads waiting on that disk's `done_wq`; each rechecks its own `r->done`. Disks are independent: each has its own queue and IRQ.
- Many threads can have requests in flight at once (up to the 21 that fit in the queue); the device may complete them in any order, and `cookies[]` maps each completion back to its `blk_req`.
- `buf` is passed as one descriptor of `len` bytes, so the buffer must be physically contiguous. Callers use direct-map memory: the buffer cache's 4 KiB blocks and `/dev/disk0`'s page.
- `blk_disk_rw` and `blk_flush` share one submission routine (`submit`).

**Flush.** `blk_flush(vol)` sends a `VIRTIO_BLK_T_FLUSH` request to the volume's disk and waits for it like a read or write, so that every write completed before it reaches stable storage (for QEMU, the host's page cache goes to the image file). It returns 0 or `-EIO` (logging `disk%d flush error`), and does nothing when the device did not offer `VIRTIO_BLK_F_FLUSH` or the disk is read-only. The efs log calls it at its commit points ([06](06-filesystems.md#commit-install-and-crash-points)).

### 9P transport (`virtio_9p.c`)

QEMU's `-device virtio-9p-device,fsdev=ID,mount_tag=TAG` (device type `VIRTIO_DEV_9P` = 9, named `9p` in `/proc/virtio`) exports a host directory through the 9P protocol. The driver is only a transport; the protocol (9P2000.L) is in `kernel/fs/ninep.c` ([06](06-filesystems.md#9pfs-host-directories)).

- **`p9_init`** finds up to `MAX_9P` = 4 devices with `virtio_find_from`, negotiating `VIRTIO_9P_F_MOUNT_TAG` (bit 0). For each: `virtq_init(…, 0, 64)` (on failure log and skip), read the mount tag, `irq_register(…, "virtio-9p", p9_irq, d)`, `DRIVER_OK`, and log `9pN: host share "TAG"`. It returns the number of devices.
- **The mount tag** is in config space: a little-endian 16-bit length, then the bytes (cut to `P9_TAG_MAX` = 31). It is read one byte at a time with the new `virtio_config_read8`, because QEMU fails wider reads that run past the end of a short config space (the tag's config is only `2 + len` bytes).
- **`p9_transact(dev, tx, txlen, rx, rxcap)`** sends one request: a two-descriptor chain, the T-message (device reads) and the reply buffer (device writes). Both must be physically contiguous kernel memory (`kmalloc`). It waits for descriptors on `free_wq` if needed, kicks, and sleeps uninterruptibly on the device's `done_wq` (`wait_what = "9P reply"`) until `p9_irq` marks the request done with the reply length. Many requests can be in flight (up to 32 with a 64-descriptor queue); 9P tags, chosen by the filesystem, are only for the server's bookkeeping. Returns the reply length or `-ENODEV`/`-ENOMEM`.
- **Statistics**: requests, bytes out and in per device, printed by `p9_print` (`/proc/9p`, and the monitor's `blk` command).

### Volumes: GPT partitions

The disk image is one GPT disk (`kernel/include/gpt_format.h`: protective MBR, header at LBA 1, 128 entries of 128 bytes, partitions 1 MiB-aligned, a backup copy of the entries and header at the end; both carry CRC32s, and macOS's `diskutil`/`hdiutil` read it). `vfs_init` calls `blk_scan_volumes`, which for each disk:

- reads the primary header at LBA 1 and checks its signature, sizes, header CRC and that the entries fit the disk; then reads the entries a page at a time and checks their CRC. If the primary fails, it tries the backup header in the last sector (`disk0: the primary GPT is damaged; using the backup`);
- turns each used entry into a volume (`disk0p3`: the partition's index in the table, so unused entries leave gaps), named by the entry's UTF-16 name (`blk_label`); an entry outside the disk is ignored with a warning. Beyond `MAX_VOLUMES` = 16, partitions are ignored with a warning;
- with no valid table, makes the whole disk one volume (`disk1`), as a bare efs image needs.

It logs each volume (`disk0p1: 16 MiB "boot"`, or `(whole disk)`). `blk_rw(vol, sector, …)` checks the request against the volume's size and adds its first sector before calling `blk_disk_rw`. The kernel never writes a partition table.

### Network RX and TX

`virtio_net_init` (from `net_init`):

1. `virtio_find(VIRTIO_DEV_NET, VIRTIO_NET_F_MAC)`; queue 0 (RX, 64) and queue 1 (TX, 64).
2. MAC from config bytes 0–5 if `VIRTIO_NET_F_MAC` was negotiated, else `02:00:00:00:00:01`.
3. Default address 10.0.2.15/24, gateway 10.0.2.2 (QEMU user networking); `net.c: parse_ip_option` may override with `ip=`.
4. `eth0.xmit = net_xmit`; post 64 receive buffers (`post_rx`, which counts each in `rx_posted`); register `net_irq`; `DRIVER_OK`; kick RX; `netif_register(&eth0)`.

**Receive** (`net_irq`, interrupt context on cpu0):

1. `virtio_ack_irq`.
2. For each completed RX chain: decrement `rx_posted`, `nb->len = len` (bytes written, including the 12-byte header), `nb_pull(nb, 12)`, `netif_rx(&eth0, nb)`. `netif_rx` (network stack) applies injected loss and queues the buffer for the `netd` thread; protocol processing never happens in the interrupt handler.
3. `refill_rx`: post fresh buffers (`post_rx`: `nb_alloc` + `virtq_add`) until `rx_posted` is back at `RX_BUFFERS` or a post fails, then kick RX once if anything was posted.
4. Reap the TX queue: free every completed transmit netbuf.

If `nb_alloc` fails, `rx_refill_failures++`; if `virtq_add` finds the ring full, someone else has topped it up. Either way the deficit stays in `rx_posted`, and the next `refill_rx`, from the next receive interrupt or the next transmit, tries again, so the ring recovers when memory does.

**Transmit** (`net_xmit`, called by the stack in the sending thread, any CPU):

1. `refill_rx` (as above), so a ring that ran dry, with no receive interrupt to refill it, is refilled by the next packet sent (TCP retransmissions keep sending).
2. `nb_push(nb, 12)` and zero the header (no checksum offload, no GSO).
3. `virtq_add(&txq, one descriptor, cookie = nb)`. If the ring is full, reap completed TX buffers in the caller and retry once; if still full, `tx_queue_full++`, free the netbuf and return -1 (the packet is dropped; TCP retransmits).
4. Kick TX. The netbuf is freed later, by `net_irq` or by a later `net_xmit` that finds the ring full.

One interrupt line serves both queues; the handler always checks both.

### Random numbers

`kernel/core/random.c` is a ChaCha20 generator with fast key erasure. Its state is a 256-bit key and a block counter; `random_get` takes `lock`, folds in any new entropy, produces ChaCha20 keystream under the key, then replaces the key with one more keystream block, so earlier output cannot be reconstructed from a later state. Entropy is xored into a 32-byte pool (`random_add`, rotating position); on the next request the pool goes into the key through one ChaCha20 block keyed by key ^ pool, and is cleared.

Sources:

- `random_init` (in `kinit`, before the drivers): the low bits of `rdtime` around short busy loops, which vary with caches, interrupts and QEMU's own scheduling.
- `rng_init` (`kernel/drivers/virtio_rng.c`): finds a virtio device of type 4 (`VIRTIO_DEV_RNG`), sets up queue 0 and posts one 64-byte device-writable buffer; the completion IRQ passes the bytes to `random_add` and logs `random: 64 bytes from virtio-rng`. QEMU fills it from the Mac's `getentropy`. `make run` and `make test` attach `-device virtio-rng-device` (in `QEMUBASE`); without one the kernel logs `random: no virtio-rng device; seeded from timer jitter`.
- `random_irq`, called by `plic.c` after every external interrupt with the cycle counter and the IRQ number: a lock-free xor into an 8-word ring (`irq_mix`), folded in with the pool on the next request.

There is no entropy estimate and nothing blocks. `/dev/random` and `/dev/urandom` (devfs, mode 0666, `random_ops`) are the same device; reads copy in 256-byte pieces and stop early with a pending signal; writes are mixed in with `random_add`. `getrandom` (system call 278) is the same generator without a descriptor; its flags (`GRND_NONBLOCK`, `GRND_RANDOM`) are accepted and ignored. libc adds `getentropy` (at most 256 bytes) on top. Users: `ssh-keygen` and `sshd` (keys, the X25519 secret, packet padding), and `crypt_gensalt_sha256`.

### RTC

`rtc_time_ns` (`kernel/drivers/goldfish_rtc.c`) reads `TIME_LOW` (offset 0) then `TIME_HIGH` (offset 4); reading the low word latches the high word, so the pair is consistent. The result is nanoseconds since the Unix epoch. If the device tree has no RTC it returns 0. Users: `do_clock_gettime` (`CLOCK_REALTIME`) and `do_gettimeofday` (`kernel/proc/cred.c`), and inode timestamps (`kernel/fs/efs.c`, `kernel/fs/vfs.c`). `CLOCK_MONOTONIC` uses `rdtime`, not the RTC. There is no way to set the time, and the RTC alarm/interrupt is not used.

### Device files: devfs

`kernel/fs/devfs.c` is a synthetic filesystem mounted on `/dev`. Inode numbers are the enum values; the table `devs[]` gives each a name, `struct chr_ops` and mode:

| Name | Ino | Ops | Mode | Behavior |
|---|---:|---|---|---|
| `console` | 2 | `tty_ops` | 0620 | The console TTY |
| `null` | 3 | `null_ops` | 0666 | Reads return 0; writes succeed |
| `zero` | 4 | `zero_ops` | 0666 | Reads fill zeros (256-byte chunks); writes succeed |
| `kmsg` | 5 | `kmsg_ops` | 0444 | `open` snapshots the log ring (`log_ring_copy`) into a `LOG_BUF_SIZE` buffer; reads walk the snapshot |
| `disk0` | 6 | `disk_ops` | 0440 | Read-only whole disk 0; size = `blk_disk_capacity(0) * 512` |
| `tty` | 7 | `ctty_ops` | 0666 | The caller's controlling terminal |
| `tty0` | 8 | `tty_ops` | 0620 | Same console TTY |
| `disk1` | 9 | `disk_ops` | 0440 | Read-only whole disk 1; present only when `blk_disk_count() > 1` |
| `ptmx` | 10 | `ptmx_ops` | 0666 | A new pseudo-terminal pair's master |
| `ttyp0` … `ttypf` | 11 … 26 | `pts_ops` | 0620 | The slaves of the pairs in use (`pty_in_use`). Owner and mode live in the pair (`pty_owner`): the opener of `/dev/ptmx` (real ids), mode 0620; `chown`/`chmod` change them (`dev_write_inode`). Other nodes refuse `chown` and `chmod` with `EPERM`. |
| `disk0p1`, … | 27 + volume | `disk_ops` | 0440 | Read-only partition (`blk_name`); only volumes that are partitions |

`dev_read_inode` marks entries `I_CHR` and sets `ip->cops`; `vfs_open` copies `cops` into the file and calls `cops->open` if present (`kernel/fs/vfs.c`). `read`, `write`, `ioctl`, `poll` and `close` on a file go through `f->cops` (`kernel/fs/file.c`, `do_ioctl`).

- `/dev/tty`: `ctty_open` (`tty_open_ctty`) returns `-ENXIO` if the caller's process has no controlling terminal; otherwise it replaces `f->cops` with `tty_ops` and, for a pty, records the tty in `f->priv` and counts the open. Its placeholder `read`/`write` exist only so `vfs_open`'s access checks pass. Kernel threads (no process) can open it.
- `/dev/disk0`, `/dev/disk1`, `/dev/disk0p1`…: `disk_of(ino)` gives a whole disk's number and `vol_of(ino)` a partition's volume; `disk_rd` reads one page at a time through `blk_disk_rw` or `blk_rw` into a temporary page, copying out the requested part. An error before any byte is transferred returns `-EIO` (also for a copy-out fault).
- `dev_readdir` lists `.`, `..` and then inodes 2 … `DEV_MAX - 1` in order, skipping disk nodes whose disk is not attached (`dev_exists`; `dev_lookup` and `dev_read_inode` use the same test), so the enum must stay dense and every entry must have a name.

### Adding a new device driver

A checklist, following the existing drivers:

1. **Describe the hardware.** For a non-virtio device, add a `struct mmio_dev` to `struct platform_info` (`kernel/include/platform.h`), a `compat_has` match in `kernel/core/fdt.c`, and printing in `platform_print` and `eu-platform` (`tools/gdb/eunuchs.py`). virtio devices are already in `platform.virtio[]`; add a `VIRTIO_DEV_*` id to `virtio.h` and a name to `device_name` in `virtio.c`.
2. **Map registers** with `ioremap(base, size)`. Remember the 32-region limit. Use `volatile` accesses.
3. **For virtio:** `virtio_find(id, wanted_features, &dev)`; read config with `virtio_config_read32`; `virtq_init` for each queue (power-of-two size ≤ 128); post any receive buffers with `virtq_add`; `irq_register`; `virtio_ready`; then `virtq_kick` queues that have buffers. Do not kick before `virtio_ready`.
4. **Buffers for DMA** must be physically contiguous. Use `kmalloc`, `page_alloc` or static data (direct map) and convert with `dma_addr`. Avoid stack buffers, or keep them within a page.
5. **Interrupt handler**: `irq_register(irq, "name", handler, arg)`. The handler runs on cpu0 with interrupts off: call `virtio_ack_irq` first, drain completions with `virtq_get` in a loop, never sleep, hand longer work to a thread (as `netif_rx` hands packets to `netd`), and `wake_up` waiters.
6. **Thread-side API**: sleep for completion with `wait_event` on a wait queue the handler wakes (set `current->wait_what` for `ps`); when `virtq_add` fails, wait on `q->free_wq` and retry, as `blk_rw` does.
7. **Call the init function** from `kmain` (if needed before threads), `kinit` (after the scheduler, before filesystems), or a subsystem init such as `net_init`. Any new `.c` in `kernel/drivers/` is compiled automatically (`KDIRS` wildcard in the `Makefile`).
8. **Expose it.** Write a `foo_print(print_fn)` and add it to `root_files[]` in `kernel/fs/procfs.c` and a command in the monitor table (`kernel/debug/monitor.c`). Add trace events to the `X(...)` list in `kernel/include/trace_events.h` with a suitable group. Use `#define LOG_SUBSYS SUBSYS_DRV` for log messages.
9. **Device file (optional).** Add an enum value before `DEV_MAX` in `kernel/fs/devfs.c` and an entry in `devs[]` with a `struct chr_ops` (`open`, `read`, `write`, `ioctl`, `poll`, `close`; the `user` flag says whether buffers are user pointers, so use `copy_to_user`/`copy_from_user` or `memcpy` accordingly). Keep the enum dense: `dev_readdir` lists every inode number up to `DEV_MAX`.
10. **QEMU options.** Attach the device in the `Makefile` (see `DISKOPTS`/`NETOPTS`), keeping `-global virtio-mmio.force-legacy=false`.

## Concurrency and locking

### Locks

| Lock | Type | Protects | Taken from |
|---|---|---|---|
| `virtqueue.lock` (`"virtqueue"`) | spinlock, irqsave | descriptor table, free list, `nfree`, avail ring, `last_used`, `cookies`, counters | `virtq_add` (threads, IRQ), `virtq_get` (IRQ, `net_xmit`) |
| `console_tty.lock` (`"tty"`), each pty's `tty.lock` (`"pty-tty"`) | spinlock, irqsave | `t`, `line`, `q`, `delims`; a pty's `out` ring | `tty_input` (IRQ), `tty_read`, `TCSETS*`, the master's read and write |
| `pty_lock` | spinlock, irqsave | pair allocation, `master`, `slaves`, `locked` | `ptmx`/`ttypN` open and close |
| `log_lock` | spinlock, irqsave | console output ordering | `console_write_locked` (TTY echo and writes), printk |
| `proc_lock` | spinlock | process group membership and signal state | `signal_send_pgrp` from `tty_input` (after the TTY lock is dropped) |
| `kpt_lock` | spinlock | kernel page table | `vm_map` via `ioremap` after `vm_init` |

Lock order observed in this code: `tty` → `log_lock` (echo and erase output happen under the TTY lock). The TTY lock is released before `signal_send_pgrp` (`proc_lock`) and before `wake_up`. `virtqueue.lock` is released before `wake_up(&q->free_wq)`. No driver lock is held across a sleep.

### Interrupt context rules

- All device handlers (`uart_irq`, `blk_irq`, `net_irq`) run on cpu0 with interrupts disabled, one at a time. They must not sleep. They do allocate memory (`nb_alloc` in `post_rx`, through `refill_rx`) and send signals (`tty_input`); the slab and `proc_lock` are interrupt-safe.
- Because every lock that an IRQ handler takes is taken with `spin_lock_irqsave` elsewhere, a thread on cpu0 holding such a lock cannot be interrupted by a handler that wants it. A thread on another CPU may hold it; the handler then spins briefly.
- `blk_irq` writes `r->done` and the latency counters without a lock. The submitting thread reads `r->done` through `wait_event`, which rechecks after every wakeup; `wake_up` provides the needed ordering.

### SMP

- Threads on any CPU can call `blk_rw` and `net_xmit` concurrently; the virtqueue lock serializes ring updates against each other and against the handler on cpu0.
- `net_xmit` and `net_irq` both reap the TX queue; the lock makes that safe.
- Several counters are updated from multiple CPUs with `STAT_ADD` (relaxed atomics): `n_reads`, `n_writes`, `n_flushes`, `sectors_*`, `n_errors`, `busy_ticks` in `blk_rw` and `blk_flush`; `tty->sigs`, `tty->out`; `rx_refill_failures`, `tx_queue_full`. They are exact but unordered.
- Some TTY state is read without the lock: `readable()` in `wait_event_interruptible` and `tty_poll` (rechecked under the lock in `tty_read`), `tty->pgrp` and `tty->sid` in `job_control`, `TIOCGPGRP`, `TIOCSPGRP`, `TIOCSCTTY`, `FIONREAD`, and `TCGETS`. A concurrent `TCSETS` can make `TCGETS` return a torn struct.
- `ioremap` updates its region table without a lock. It is called at boot, by `virtio_print` (monitor or `/proc/virtio`), and once lazily by `rtc_time_ns`, which may run concurrently on several CPUs the first time.
- `irq_register` does a read-modify-write of the PLIC enable register without a lock; all registrations happen during single-threaded init.

## Interfaces

### Kernel functions

| Function | File | Used by |
|---|---|---|
| `void *ioremap(uintptr_t pa, size_t size)` | `mm/vmm.c` | every driver |
| `uintptr_t dma_addr(const void *va)` | `drivers/virtio.c` | virtio drivers |
| `int irq_register(u32 irq, const char *name, irq_handler_t, void *arg)` | `arch/riscv/plic.c` | drivers |
| `void plic_init(void)`, `void plic_handle(void)` | `arch/riscv/plic.c` | `kmain`, `trap.c` |
| `int virtio_find(u32 id, u64 want, struct virtio_dev *)` | `drivers/virtio.c` | virtio drivers |
| `int virtq_init(dev, q, index, num)`, `void virtio_ready(dev)` | `drivers/virtio.c` | virtio drivers |
| `int virtq_add(q, bufs, n, cookie)`, `void virtq_kick(dev, q)`, `void *virtq_get(q, &len)` | `drivers/virtio.c` | virtio drivers |
| `u32 virtio_ack_irq(dev)`, `u32 virtio_config_read32(dev, off)`, `u8 virtio_config_read8(dev, off)` | `drivers/virtio.c` | virtio drivers |
| `int blk_init(void)` (returns the number of disks), `int blk_disk_count(void)`, `u64 blk_disk_capacity(int disk)`, `int blk_disk_rw(int disk, u64 sector, void *buf, u32 len, bool write)` | `drivers/virtio_blk.c` | `kinit`, devfs |
| `void blk_scan_volumes(void)` (sleeps), `int blk_count(void)` (volumes), `u64 blk_capacity(int vol)` (sectors; 0 for a bad number), `const char *blk_name(int vol)`, `const char *blk_label(int vol)` | `drivers/virtio_blk.c` | `vfs_init`, devfs, bcache messages |
| `int blk_rw(int vol, u64 sector, void *buf, u32 len, bool write)` | `drivers/virtio_blk.c` | `fs/bcache.c`, devfs |
| `int blk_flush(int vol)` | `drivers/virtio_blk.c` | `fs/log.c` (commit and recovery) |
| `int p9_init(void)`, `int p9_count(void)`, `const char *p9_tag(int i)`, `long p9_transact(int i, const void *tx, u32 txlen, void *rx, u32 rxcap)`, `p9_print` | `drivers/virtio_9p.c` | `kinit`, `vfs_init`, `fs/ninep.c`, procfs, monitor |
| `int virtio_find_from(int from, u32 id, u64 want, struct virtio_dev *dev)` | `drivers/virtio.c` | `blk_init` (`virtio_find` is the `from = 0` form) |
| `int virtio_net_init(void)` | `drivers/virtio_net.c` | `net/net.c: net_init` |
| `bool rng_init(void)` | `drivers/virtio_rng.c` | `kinit` |
| `void random_init(void)`, `void random_get(void *, size_t)`, `void random_add(const void *, size_t)`, `void random_irq(u64)` | `core/random.c` | `kinit`, devfs, `plic.c`, virtio-rng, `getrandom` |
| `void console_init/putc/write`, `console_write_locked`, `console_getc[_nowait]` | `core/console.c`, `core/printk.c` | printk, monitor, TTY |
| `void console_enable_irq(void)`, `console_rx_char(char)` | `core/console.c` | `kmain`, UART IRQ |
| `void tty_init(void)`, `void tty_input(char)`, `void tty_input_end(void)`, `void tty_query_size(void)` | `drivers/tty.c` | `kmain`, console |
| `void tty_set_ctty(struct proc *)`, `struct tty *tty_console(void)` | `drivers/tty.c` | `proc/proc.c` |
| `const struct chr_ops tty_ops`, `ptmx_ops`, `pts_ops`; `int tty_open_ctty(struct file *)`; `bool pty_in_use(int)` | `drivers/tty.c` | devfs |
| `const char *tty_name(struct tty *)` | `drivers/tty.c` | procfs (`/proc/PID/stat`'s tty) |
| `u64 rtc_time_ns(void)` | `drivers/goldfish_rtc.c` | time syscalls, efs, VFS |
| `blk_print`, `virtio_print`, `tty_print`, `irq_print` | various | monitor, procfs |

### System calls

No device-specific system calls. Devices are reached through `open`/`read`/`write`/`ioctl`/`ppoll`/`close` on `/dev` files. `ioctl` on a file without `cops->ioctl` returns `-ENOTTY` (`do_ioctl`), which is how `isatty` fails on pipes. The TTY ioctls are listed above. `clock_gettime(CLOCK_REALTIME)` and `gettimeofday` read the RTC.

### /proc files

| File | Generator | Contents |
|---|---|---|
| `/proc/interrupts` | `irq_print` | per-CPU timer/IPI/external counts; per-PLIC-source count, time (µs), handler symbol; spurious claims |
| `/proc/blk` | `blk_print` | one block per disk (`diskN: virtio-blk ...`), with its volumes (`volume N: disk0p3 root sectors A-B (M MiB)`): capacity, queue size and free descriptors, IRQ, reads/writes (count and KiB), flushes (`(no write cache)` if the device has none), errors, average and max latency, in-flight count |
| `/proc/9p` | `p9_print` | per 9P device: tag, requests, bytes out and in |
| `/proc/virtio` | `virtio_print` | every virtio slot: base, IRQ, device type, version, status register |
| `/proc/tty` | `tty_print` | session, foreground group, size, termios flags, line being edited, queued entries and complete lines, in/out/dropped/signals; a line per pty in use |

### Monitor commands

| Command | Shows |
|---|---|
| `irq` | `irq_print` |
| `blk` | `blk_print`, `p9_print` and `virtio_print` |
| `tty` | `tty_print` |
| `plat`, `dtb` | platform summary and device tree (where devices are) |
| `traps` | exception/interrupt counters |
| `net` | interfaces (including `eth0` statistics kept by the stack) |

### Boot options and build settings

- No driver-specific boot options. `log=drv:<level>` controls messages from `virtio.c`, `virtio_net.c`, `tty.c` and `plic.c` (`SUBSYS_DRV`); `log=blk:<level>` controls `virtio_blk.c`. `trace=blk` and `trace=irq` select the related trace groups. `ip=` (network stack) overrides `eth0`'s address. `break` enters the monitor before interrupts are set up.
- QEMU must run with `-global virtio-mmio.force-legacy=false` (the Makefile's `DISKOPTS` sets it); each disk is a `-drive ... -device virtio-blk-device` pair (`make run` attaches `disk.img`, the tests `build/fs.img`: one GPT disk each) and the NIC `-device virtio-net-device` (`Makefile`).

## Debugging and observability

**First look.** `irq` (or `cat /proc/interrupts`) shows whether a device's interrupts arrive at all and how long its handler takes. `blk` shows I/O counts, latency and the in-flight count, plus the status register of every virtio slot. `tty` shows the termios flags, who owns the terminal, and what input is queued.

**Boot log.** Each driver logs one line on success: `virtio%d: <type> device at ... irq ..., features ...`, `irq N -> name`, `diskN: M MiB (...)` per disk, `eth0: virtio-net, MAC ...`, `PLIC at ..., hart H S-mode context C`. `dmesg`, `/dev/kmsg` or GDB `eu-dmesg` show them. `eu-platform` in GDB shows the device addresses and IRQs from the device tree.

**Trace events.**

| Event | Group | Fields |
|---|---|---|
| `irq_entry`, `irq_exit` | IRQ | cause; `irq_exit` also has the last PLIC source |
| `blk_submit` | BLK | sector, length, write |
| `blk_done` | BLK | sector, status, latency µs |
| `tty_signal` | PROC | signal, foreground group |

View with `trace show` in the monitor, `eu-trace` in GDB, or a Perfetto export (`trace dump`). IRQ slices appear on each CPU's track.

**Sleeping threads.** A thread blocked in the TTY shows `wait_what` `"tty read"`; one blocked on the disk shows `"disk I/O"` (`ps`/`sched` in the monitor). Wait queue names: `tty-read`, `blk-io`, `virtq-desc`.

**Typical messages and failures.**

| Message | Meaning |
|---|---|
| `virtio%d: legacy (version 1) interface; run QEMU with -global virtio-mmio.force-legacy=false` | QEMU presented the legacy transport |
| `virtio%d: device does not offer VIRTIO_F_VERSION_1` / `device rejected features` | Handshake failed; status set to FAILED |
| `no virtio block device` then panic `no disk: ...` | No `-drive`/`virtio-blk-device` on the QEMU command line |
| `diskN: M MiB (S sectors), queue of Q descriptors` | One line per disk found, numbered in discovery order |
| `virtio-blk: cannot set up the request queue` / `virtio-net: cannot set up the queues` | `virtq_init` failed (queue already ready, max 0, or no memory) |
| `no virtio network device (make run attaches one)` | Informational; networking runs on `lo` only |
| `blk_rw: bad request disk0p3 sector ... len ...` / `blk_disk_rw: bad request diskN ...` | Caller passed a length not a multiple of 512 or beyond the disk |
| panic `blk_disk_rw: buffer %p crosses a page outside the direct map` | A kernel-stack buffer was used for disk I/O and crosses a page |
| panic `dma_addr: %p is not mapped` | A DMA buffer address is not mapped in the kernel page table |
| `diskD read/write error at sector N (status S)` | Device returned a non-OK status (`IOERR` 1, `UNSUPP` 2), or `0xff` meaning it never wrote it |
| `diskD flush error (status S)` | A `FLUSH` request failed; the efs commit treats it as a failed write |
| `virtqueue %u: completion for descriptor %u with no request` | Ring corruption or a double completion |
| `irq_register(%u, %s) failed` | No PLIC, IRQ out of range (≥ 64) or already taken |
| `spurious PLIC claims: N` (non-zero) | A source fired with no handler registered |
| panic `ioremap: too many regions` | More than 32 distinct MMIO ranges |

**Interrupt never arrives.** Check `irq` counts. If zero: check `plat` for the IRQ number, that `irq N -> name` appeared at boot, and the device's status in `/proc/virtio` (should include `DRIVER_OK`, 0x4, and `FEATURES_OK`, 0x8; typically 0xf). If `blk` shows requests in flight while the count does not move, the device did not complete them: check the descriptors. With GDB, `vq` in `virtio_blk.c` holds the ring pointers; `vq.used->idx` vs. `vq.last_used` tells whether completions are pending but not consumed.

**Terminal problems.** "Input does nothing": `tty` shows whether bytes are arriving (`in`), whether a partial line is being edited, and the foreground group; a program that is not in the foreground group gets SIGTTIN. "Characters echo twice/not at all": check `echo` and `icanon` in `tty`. Programs that exit without restoring raw mode leave the terminal raw; the shell restores its saved modes when a job ends (`esh`, `term_take`).

**Tests.** `user/bin/utests.c: t_tty` checks `isatty`, `tcgetattr`/`tcsetattr`, `tcgetpgrp`, opening `/dev/tty`, and SIGTTIN for a background reader. Disk and network drivers are exercised indirectly by every filesystem and network test.

## Limitations and known issues

**General**

- 9P requests wait uninterruptibly, like disk I/O: a host that never answers hangs the caller. The reply length is trusted as the device reports it (the filesystem checks message framing). The per-device statistics are not atomic.
- One UART TTY, up to four virtio-blk devices (only disks 0 and 1 get `/dev` nodes), the first virtio-net device. `blk_init` stops scanning at the first block device that fails the handshake (for example a legacy one), so disks after it are not found. No hotplug, no driver unload, no device reset after errors.
- Driver initialization is hard-coded in `kmain`, `kinit` and `net_init`; there is no driver registry or device-tree match table for drivers.
- All device interrupts go to cpu0. Under heavy I/O, cpu0 does all interrupt work.
- The PLIC context is computed as `2 * boot_hart + 1`, which matches QEMU `virt` but is not read from the device tree's `interrupts-extended`.
- Handler time in `/proc/interrupts` for the UART includes time spent in the monitor when it was entered with `Ctrl-]` (the monitor runs inside `uart_irq`).

**virtio**

- Queues are capped at 128 descriptors (one page). No indirect descriptors, no `EVENT_IDX`, no notification or interrupt suppression: every submission kicks the device and every completion interrupts.
- `virtio_find` does not wait for the reset to read back 0, and config-space reads do not use the config generation counter (`capacity` is read as two 32-bit halves).
- `virtq_init` does not check `kzalloc` for `cookies`, and leaks the ring page on later failure paths.
- Configuration-change interrupts are acknowledged and ignored.

**Block**

- Requests are a single data segment; there is no scatter-gather and no check of the device's `seg_max`/`size_max`.
- All waiters share `done_wq`, so each completion wakes every waiting thread.
- Disk waits are uninterruptible; a hung device hangs the calling threads in D state.
- Error handling is reporting only: no retries, and `/dev/disk0` is read-only.

**Network**

- No offloads (checksum, GSO), no `MRG_RXBUF`, no multiqueue, no link status.
- `rx_refill_failures`, `tx_queue_full` and `rx_posted` are not reported anywhere.
- TX completions are reaped only from the interrupt handler or when the ring is full.

**TTY**

- Pseudo-terminals: 16 static pairs (about 150 KiB); a slave belongs to the opener of `/dev/ptmx`, `grantpt` gives it to the caller, and `login` and `sshd` give it to the user who logs in; no packet mode, `TIOCSIG` or master-side settings.
- Speed, character size, parity, the delays and `CREAD` change nothing; `IXOFF`, `XCASE`, `ECHOPRT` and `PENDIN` are not implemented.
- The size is only as good as the terminal's reports: a terminal that answers neither `ESC [ 18 t` nor cursor-position queries stays at 24 × 80 until `stty rows`/`cols`.
- The hangup on session leader exit goes only to the foreground group, not to stopped background jobs.
- Console output is polled with interrupts off under `log_lock`, 256 bytes per chunk; a large write delays interrupts on that CPU for the time it takes the UART to accept 256 bytes.
- `Ctrl-]` cannot be passed through to programs.

**RTC and devfs**

- The RTC is read-only; no `settimeofday`/`clock_settime` path, no alarm.
- `rtc_time_ns` maps its page lazily without a lock.
- `/dev/disk0` returns `-EIO` for a copy-out fault before any data is transferred, instead of `-EFAULT`. `/dev/console` and `/dev/tty0` are the same device, and so is `/dev/tty` for a process on the console. The devfs header comment lists only five devices.

## Potential improvements

1. **Expose driver counters** — Print `rx_refill_failures`, `tx_queue_full`, posted RX buffers (`rx_posted`) and TX in-flight in `/proc/net` or the `net` command, so a receive ring starved by allocation failures can be seen. Impact: low. Effort: small.
2. **Use the config generation counter** — Read 64-bit config fields under ConfigGeneration (0x0fc), and wait for Status to read 0 after reset. Cheap spec compliance that matters on real hardware or other hypervisors. Impact: low. Effort: small.
3. **Per-request completion for block I/O** — Give each `blk_req` its own wait entry (or wake only the owner thread) instead of waking every waiter on `done_wq`. Reduces wakeups and context switches under concurrent I/O. Impact: medium. Effort: small.
4. **Send `SIGHUP` to background jobs** — `TIOCSPGRP` and `TIOCSCTTY` are validated now; still to do: hang up background jobs too when the leader exits. Impact: medium. Effort: small.
5. **Buffered, interrupt-driven UART output for the TTY** — Queue user output and drain it on the THR-empty interrupt, keeping polled output for printk and panics. Removes long interrupts-off windows during large writes. Impact: medium. Effort: medium.
6. **Unit tests for the line discipline** — Done: `kernel/tests/test_tty.c` drives a pty from a kernel test (erase, kill, word erase, `^V`, `^D` placement, mode switches, echo, the line limit). A full input queue can't be reached through a pty master, which waits for room.
7. **Notification suppression and TX batching** — Negotiate `VIRTIO_F_EVENT_IDX` or honor `used->flags`, and avoid a kick per packet; reap TX completions without an interrupt per frame. Fewer VM exits under load. Impact: low. Effort: medium.
8. **Scatter-gather and indirect descriptors for block requests** — Allow multi-segment buffers (respecting `seg_max`/`size_max`) so larger I/O and non-contiguous buffers (kernel stacks, user pages) work without the page-crossing panic. Impact: low. Effort: medium.
9. **`/dev` nodes for every disk** — Generate whole-disk `diskN` entries from `blk_disk_count()` instead of the two fixed enum values, so disks 2 and 3 (which the driver already supports) can be read; partitions already get nodes. Impact: low. Effort: small.
10. **A small driver registry** — A table of `{ virtio device id or DT compatible, init function }` walked at boot, plus a common place to register `/proc` and monitor printers, instead of hard-coded calls in `kinit`/`net_init`. Makes adding drivers a one-file change. Impact: low. Effort: medium.
11. **Thread-safe `ioremap` and eager RTC mapping** — Take `kpt_lock` around the region table in `ioremap` and map the RTC at boot, so no MMIO mapping happens lazily on a hot path. Impact: low. Effort: small.
