# Files and filesystems

This subsystem turns one or more virtio disks, and directories shared by the host, into a Unix file tree. Four filesystem types sit under a small VFS: 9pfs, a client for directories on the Mac shared through virtio-9p, mounted on `/mnt/<tag>`; efs, an on-disk filesystem with a write-ahead log in the xv6 style; devfs, mounted on `/dev`; and procfs, a read-only view of kernel state on `/proc`. It also provides the file objects and per-process descriptor tables behind every `read`/`write`, plus pipes and `ppoll`. A host tool (`tools/mkfs/mkfs.c`) builds efs images and checks them (fsck).

## Responsibilities and scope

**In scope:**

- **Buffer cache** (`bcache.c`): 128 cached 4 KiB disk blocks, keyed by (disk, block).
- **Write-ahead log** (`log.c`): makes every efs change atomic across power failures, with crash-point injection for testing.
- **efs** (`efs.c`): block and inode allocation, the block map (direct, indirect and double-indirect blocks), file read/write/truncate, and directories.
- **VFS** (`vfs.c`): the inode table, mounts (choosing the volumes for `/`, `/home`, `/boot` and `/boot.old` by GPT partition name or efs label), path lookup, permission checks, and the namespace operations (create, mkdir, unlink, link, rename, getcwd).
- **Files and descriptors** (`file.c`): `struct file`, 32-slot descriptor tables, and the file system calls.
- **Pipes** (`pipe.c`), **`ppoll`** (`poll.c`), **devfs** (`devfs.c`) and **procfs** (`procfs.c`).
- **9pfs** (`ninep.c`): a 9P2000.L client for host directories.
- **Host tools**: `mkfs`/`fsck` (`tools/mkfs/mkfs.c`) and their host test (`tests/host/test_fsck.py`).

**Out of scope (owned by other subsystems):**

- The block driver and the partition tables. `blk_scan_volumes`, `blk_rw`, `blk_count`, `blk_capacity`, `blk_name`, `blk_label` and `blk_print` are in `kernel/drivers/virtio_blk.c`. Filesystems live on *volumes*: the GPT partitions of a disk, or a whole disk that has no partition table, numbered 0..`blk_count()-1` disk by disk in table order. The filesystem calls `blk_rw` synchronously: the caller sleeps until the request completes.
- The TTY line discipline (`tty_ops`, `kernel/drivers/tty.c`). devfs only exposes it as `/dev/console`, `/dev/tty0` and `/dev/tty`.
- Sockets (`kernel/net/socket.c`). They are `struct file`s with their own `chr_ops`, and they plug into `ppoll` through `chr_ops.poll`.
- Credentials and the `chmod`/`chown`/`access`/`utimensat` system calls. These live in `kernel/proc/cred.c`, but they use `vfs_permission`, `namei` and `write_inode` from this subsystem.
- `exec`, which reads a whole program (or a `#!` script, then its interpreter) with `vfs_read_all` (`kernel/proc/proc.c`).
- The generators behind most `/proc` files (`pmm_print`, `tcp_print`, ...). procfs only calls them.

## Source map

| File | Role |
|---|---|
| `kernel/include/fs.h` | All in-kernel FS types (`buf`, `inode`, `file`, `super_block`, `fs_ops`, `chr_ops`, `kdirent`) and prototypes; documents the lock order. |
| `kernel/include/efs_format.h` | On-disk efs format, shared by the kernel and the host tool (only `<stdint.h>` types). |
| `lib/include/uapi/fs.h` | ABI: `O_*`, `F_*`, `S_*`, `struct stat` (with `st_mtim`/`st_ctim` timespecs), `UTIME_NOW`/`UTIME_OMIT`, `struct dirent`, `R_OK..`, `PATH_MAX` (256), `NAME_MAX` (59). |
| `kernel/fs/bcache.c` | Buffer cache: `bread`, `bwrite`, `brelse`, `bpin`/`bunpin`, LRU, statistics. |
| `kernel/fs/log.c` | Write-ahead log: `log_begin`/`log_end`/`log_write`, `commit`, `install`, recovery in `log_create`, crash points, `log_sync`. |
| `kernel/fs/efs.c` | efs `fs_ops`: `balloc`/`bfree`, inode read/write/alloc/free, `bmap`, `efs_truncate`, `efs_read`/`efs_write`, directories, `efs_mount`, `efs_label`. |
| `kernel/fs/vfs.c` | Inode cache (`iget`/`iput`/`ilock`), `vfs_mount`/`vfs_mount_disk`, `volume_labeled`, `vfs_permission`, `walk`/`namei`/`nameiparent`, `vfs_open`, `vfs_mkdir`, `vfs_unlink`, `vfs_link`, `vfs_rename`, `vfs_getcwd`, `vfs_read_all`, `vfs_init`, `fs_error`. |
| `kernel/fs/file.c` | `file_read`/`file_write`/`file_close`, descriptor tables (`fd_install`, `files_fork`, `files_exec`, `files_close_all`), file system calls `do_*`. |
| `kernel/fs/pipe.c` | 4 KiB ring pipes, `pipe_create`, `/proc/pipes`. |
| `kernel/fs/poll.c` | `poll_wait`, `file_poll`, `do_ppoll`. |
| `kernel/fs/devfs.c` | `/dev`: `console`, `null`, `zero`, `kmsg`, `disk0`, `disk1` (whole disks), `disk0p1`… (partitions), `tty`, `tty0`. |
| `kernel/fs/ninep.c` | 9pfs: 9P2000.L messages, nodes and fids, the `fs_ops`, `p9_mount` (`ninep_type`). |
| `kernel/fs/procfs.c` | `/proc`: global files, `/proc/net/*`, `/proc/<pid>/*`, `/proc/self`, `seq_print`. |
| `kernel/proc/cred.c` | `do_fchmod`, `do_fchmodat`, `do_fchownat`, `do_faccessat` (FS-adjacent). |
| `tools/mkfs/mkfs.c` | Host `mkfs [--label NAME] IMAGE SIZE_MB specs...` and `mkfs --check IMAGE` (fsck). |
| `tests/host/test_fsck.py` | Injects seven kinds of corruption into an image and checks that fsck reports each (plus a clean fresh image). |
| `kernel/tests/test_fs.c` | KTESTs: leak checks, sparse files and truncate, path walk, error and free-count consistency. |
| `tools/run_tests.py`, `user/bin/utests.c: scenario` | Multi-boot persistence and power-failure scenarios. |

## Concepts and data structures

### On-disk format (efs)

All sizes come from `efs_format.h`. A block is `EFS_BSIZE` = 4096 bytes, which is 8 sectors (`EFS_SECTORS_PER_BLOCK`). Block numbers are `uint32_t`, and block 0 never appears in a pointer, so 0 means "no block".

**Layout.** `tools/mkfs/mkfs.c: do_mkfs` decides it:

| Region | Blocks | Default image (`FS_MB=64`, 16384 blocks) |
|---|---|---|
| boot block (unused) | 1 | 0 |
| superblock | 1 | 1 |
| log header | 1 | 2 (`logstart`, always 2) |
| log data | `EFS_LOGSIZE` = 64 | 3–66 |
| inode table | ⌈`ninodes` / `EFS_IPB`⌉ = 2048/32 = 64 | 67–130 (`inodestart`) |
| free bitmap | ⌈`size` / 32768⌉ | 131 (`bmapstart`) |
| data | the rest | 132–16383 (`datastart`), 16252 blocks |

`nlog` = `EFS_LOGSIZE + 1` = 65 (header included). mkfs gives one inode per 8 blocks (32 KiB of disk), at least 1024: 2048 for the default 64 MiB image, 1024 for 32 MiB or smaller disks (images made before this change always have 1024). The kernel takes `ninodes` from the superblock. One bitmap block covers 32768 blocks (128 MiB). The bitmap has one bit per block of the whole disk, so mkfs marks metadata blocks 0..`datastart-1` as used.

**`struct efs_super`** (64 bytes, in block 1): `magic` = `EFS_MAGIC` 0x53465545 ("EUFS"), `version` = 1, `bsize`, `size` (total blocks), `ninodes`, `nlog`, `logstart`, `inodestart`, `bmapstart`, `datastart`, `mkfs_time` (ns since the epoch), and `label[16]`, the volume label (`root`, `home`; NUL-padded, not necessarily NUL-terminated when all 16 bytes are used). Images made before the label existed have zeros there, which reads as an empty label; the version was not bumped.

**`struct efs_dinode`** (128 bytes, `_Static_assert`ed; `EFS_IPB` = 32 per block). Inode `i` is at block `inodestart + i/32`, slot `i%32`.

| Offset | Field | Notes |
|---:|---|---|
| 0 | `u16 type` | `EFS_T_FREE` 0, `EFS_T_DIR` 1, `EFS_T_FILE` 2, `EFS_T_SYMLINK` 3 (the data is the target path, without a NUL) |
| 2 | `u16 nlink` | directory entries naming it (directories count `.` and each child's `..`) |
| 4 | `u16 mode` | permission bits only (07777); the type comes from `type` |
| 6 | `u16 uid`, 8 `u16 gid` | 16-bit ids |
| 10 | `u16 reserved0` | |
| 12 | `u32 flags` | unused by the kernel |
| 16 | `u64 size` | bytes |
| 24 | `u64 mtime`, 32 `u64 ctime` | ns since the epoch (`rtc_time_ns`) |
| 40 | `u32 addrs[14]` | 12 direct, `[12]` single-indirect, `[13]` double-indirect |
| 96 | `u8 reserved[32]` | |

Inode 0 is never used, because a directory entry with `ino == 0` marks a free slot. The root directory is inode 1 (`EFS_ROOT_INO`).

**Block map** (`kernel/fs/efs.c: bmap`; mirrored in `mkfs.c: bmap` and `file_block`). An indirect block holds `EFS_NINDIRECT` = 1024 `u32` pointers.

```
file block bn            where
0 .. 11                  addrs[bn]                                      (48 KiB)
12 .. 1035               ind = addrs[12];  ind[bn-12]                   (+4 MiB)
1036 .. 1036+1048575     dbl = addrs[13];  dbl[(bn-1036)/1024][(bn-1036)%1024]  (+4 GiB)
```

`EFS_MAXFILE` = (12 + 1024 + 1024²) × 4096 = 4,299,210,752 bytes. In practice the disk is the limit: 16252 data blocks in the default image. A pointer of 0 inside the map is a hole, which reads as zeros (`efs_read` uses a static zero block).

**Directories** are ordinary files made of `struct efs_dirent` records (64 bytes, `EFS_DPB` = 64 per block): `u32 ino` and `char name[60]` (`EFS_NAMELEN` = 59 plus NUL). `ino == 0` is a free slot. Every directory has `.` and `..`, and the root's `..` points to itself. Entries are never compacted, so a directory never shrinks.

**`struct efs_logheader`** (272 bytes, in block `logstart`): `magic` = `EFS_LOG_MAGIC` 0x474f4c45 ("ELOG"), `n` (committed blocks; 0 means the log is empty), `u64 seq`, and `u32 blocks[64]`, the home block number of each log data block. The log data blocks follow the header in order: log data block `i` is at `logstart + 1 + i`.

### Buffer cache (`struct buf`, `bcache.c`)

| Field | Meaning |
|---|---|
| `disk`, `blockno` | which volume (`blk_rw` numbering) and which 4 KiB block in it is cached here |
| `valid` | `data` holds the block's contents |
| `error` | the last read failed: `data` is zeros and must not be logged |
| `refcnt` | holders (protected by `bc_lock`) |
| `pins` | held by the log until installed; a pinned buffer is never recycled |
| `lock` | a sleeping mutex; `bread` returns the buffer locked |
| `lru` | position in the global LRU list (most recently used first) |
| `data` | one zeroed page from `page_alloc_zeroed` |
| `get_site`, `last_used` | debugging: return address of the last `bread`, `rdtime` of the last release |

`NBUF` = 128, so the cache holds 512 KiB, shared by every disk. Every efs read and write goes through it, including the log's own blocks.

### The log (`struct efs_log`, private to `log.c`)

| Field | Meaning |
|---|---|
| `lock` | spinlock over the fields below |
| `sb` | the filesystem, for `fs_error` reports |
| `opmax` | blocks reserved per operation (below) |
| `warned` | an operation has already been reported for logging more than `opmax` |
| `wq` | `"log-space"` wait queue for `log_begin` |
| `disk` | the disk of the filesystem this log belongs to (`sb->disk`) |
| `start` | header block number (`esb->logstart`) |
| `outstanding` | operations between `log_begin` and `log_end` (outermost level only) |
| `syncing` | threads waiting in `log_sync`; while it is nonzero `log_begin` admits no new top-level operation |
| `committing` | a commit is in progress; no new operation may start |
| `n`, `blocks[64]` | distinct blocks modified by the current transaction, with their home numbers |
| `seq` | next transaction number |
| `size` | log blocks this log may fill: 64, or fewer with `fs.logsize=` (never below `opmax`) |
| `crash_at` | armed crash point (`fs.crash=` or `efs_arm_crash`) |
| `commits, logged, absorbed, recovered, max_n, commit_ticks` | statistics for `log_print` |

`opmax` is the space reserved for each operation: `MAXOPBLOCKS` (16) plus one per block of the free-block bitmap, since freeing a large file can touch every bitmap block, capped at the log size (64, with a warning at mount). A filesystem of up to 128 MiB has one bitmap block, so `opmax` is 17. `log_begin` admits an operation while `n + (outstanding + 1) * opmax <= size`. The boot option `fs.logsize=N` lowers `size` (for every efs log; clamped to `opmax`..64), so that with `fs.logsize=1` one operation runs at a time and nearly every one commits: a test of the full-log paths (the `small log` stage). The 64-block array stays the hard limit for an operation that logs more than it reserved. `file.c` sizes `WRITE_CHUNK` (4 blocks = 16 KiB per transaction) to fit inside `MAXOPBLOCKS`. Each thread carries `fs_op_depth` (`kernel/include/sched.h`) so operations can nest, and `fs_op_blocks`, the blocks its current outermost operation has added to the log.

### VFS objects (`fs.h`)

- **`struct super_block`**: one per mount.
  - `type` and `ops`.
  - `root`: the root inode of this filesystem.
  - `covered`: the directory it is mounted on, `NULL` for `/`.
  - `ns_lock`: a mutex that serializes all namespace changes.
  - `path[PATH_MAX]` (where it is mounted; `mount(2)` takes targets up to `PATH_MAX`), `source[32]` (what: `disk0p4`, a 9P tag, `devfs`, `proc`), `priv` (efs: `struct efs_info`), `errors`, which counts `fs_error` and `fs_io_error` reports, `wb_errors`, which counts lost writes (for `fsync`), `flags` (`SB_RDONLY`, `SB_ERRORS_RO`), and `evicted_seq` (the newest `dirty_seq` of an inode dropped from the cache).
  - `dev`: the mount's number, 1, 2, … in the order `vfs_mount_disk` is called (`/` is 1, then `/home`, `/boot` and `/boot.old` when those volumes exist, `/dev`, `/proc`, and the 9P shares), reported as `st_dev`.
- **`struct inode`**: one in-memory copy per (sb, ino) while referenced.
  - `refcnt` is protected by `icache_lock`. Everything else is protected by `lock`, a mutex.
  - `valid` is set by the first `ilock`, which calls `read_inode`.
  - Generic copies of the inode fields: `type` (`enum itype`: `I_FREE`, `I_DIR`, `I_FILE`, `I_CHR`, `I_LNK`), `nlink`, `mode`, `uid`, `gid`, `size`, `mtime`, `ctime`, `rdev`.
  - `cops`: device or synthetic-file hooks.
  - `mounted`: the filesystem mounted on this directory.
  - `u.efs`: a full copy of the `efs_dinode`, including `addrs`.
- **`struct efs_info`** (`efs.c`): a copy of the superblock, the log pointer, `bhint` (the next place to look for a free block), and the in-memory counters `nfree_blocks` and `nfree_inodes`. `alloc_lock`, a spinlock, guards `bhint` and the two counters; the bitmap and inode blocks themselves are guarded by their buffer locks.
- **`struct fs_ops`**: `read_inode`, `write_inode`, `alloc_inode`, `free_inode`, `read`, `write`, `truncate`, `lookup`, `link`, `unlink`, `readdir`, `begin_op`, `end_op`, `stat_fs`, `sync` (make every completed operation durable; efs only), `statfs` (block and inode counts for `statfs(2)`; efs only) and `unmount` (free the filesystem's state once the VFS has synced and dropped its inodes and pages; efs and 9pfs), plus four optional hooks for filesystems that work by name rather than by allocating inodes and editing directories (9pfs): `create` (make a file or directory and return it locked), `remove`, `rename`, and `refresh` (re-read attributes that may have changed elsewhere). When present, the VFS calls them instead of its generic code (see Opening and creating, Namespace operations). Any of them may be `NULL`. devfs and procfs provide only `read_inode`, `lookup` and `readdir`. Because they have no `alloc_inode`, `link`, `unlink` or `write_inode`, the VFS returns `EPERM` for creates, removals, chmod and chown on them.
- **`struct chr_ops`**: `open`, `read`, `write`, `close`, `ioctl` and `poll`. They are used for devices, procfs files, pipes and sockets. When `f->cops->read` or `write` is set, `file_read`/`file_write` call it instead of `fs_ops`.

**The inode "cache" is not a cache.** `iput` frees the in-memory inode as soon as `refcnt` reaches 0 (`kernel/fs/vfs.c: iput`). Every later `iget` + `ilock` therefore re-reads the dinode, which usually comes from the buffer cache. The `icache` list holds exactly the inodes that are referenced (`icache_busy` counts them for leak tests).

### Files and descriptors

**`struct file`** (`fs.h`):
- `refcnt`, protected by `file_lock` in `file.c`;
- `ip` (`NULL` for pipes and sockets);
- `off`, `flags` (the `O_*` flags given to open), `readable`, `writable`;
- `cops`;
- `priv` and `priv_len`: the procfs or kmsg snapshot, or the `struct pipe`;
- `path[64]`, for debugging. Pipes use `"pipe:[n] read"` or `"pipe:[n] write"`.

**Descriptor table**: `struct proc` has `files[32]` (`NOFILE`), `fd_flags[32]` (only `FD_CLOEXEC`) and `cwd` (`kernel/include/proc.h`). Several descriptors and processes can share one `struct file`, and with it the offset (`dup`, `fork`).

### Pipes

**`struct pipe`** (`pipe.c`):
- `lock` (a mutex);
- `buf`: one page, `PIPE_SIZE` = 4096 bytes;
- `rpos` and `wpos`: monotonic counters, so the number of buffered bytes is `wpos - rpos`;
- `readers` and `writers`: open ends;
- `ends`: the struct files still using the pipe. It is decremented atomically, and the last closer frees the pipe;
- `rwait` and `wwait`: wait queues;
- `id`, `total`, and a list node for `/proc/pipes`.

### procfs inode numbering

| Range | Object |
|---|---|
| 1 | `/proc` |
| 2 .. 2+NROOT-1 | global files in `root_files[]` order: `meminfo slabinfo interrupts threads sched procs mounts bcache blk icache trace virtio uptime pipes tty cpus lockdep profile` (18) |
| `NET_DIR` = 0x80000 | `/proc/net` |
| 0x80001..0x80005 | `dev arp tcp udp stats` |
| `PID_BASE` + pid×8 (`PID_BASE` = 0x100000) | `/proc/<pid>` |
| … + 1..6 | `status maps fds stack ustack cmdline` |

### devfs inode numbering

| ino | name | ops | mode |
|---:|---|---|---|
| 1 | `/dev` | — | 0755 |
| 2 | `console` | `tty_ops` | 0620 |
| 3 | `null` | read: EOF, write: sink | 0666 |
| 4 | `zero` | read: zeros, write: sink | 0666 |
| 5 | `kmsg` | snapshot of the log ring | 0444 |
| 6 | `disk0` | whole disk 0, read-only | 0440 |
| 7 | `tty` | controlling terminal (`ctty_open` swaps in `tty_ops`) | 0666 |
| 8 | `tty0` | `tty_ops` | 0620 |
| 9 | `disk1` | whole disk 1, read-only; exists only if a second disk is attached | 0440 |
| 10 + v | `disk0p1`, `disk0p3`, … | partition volume `v` (`blk_name(v)`), read-only; only volumes that are partitions (a whole-disk volume is its disk's node), up to `MAX_VOLUMES` = 16 | 0440 |

All devfs inodes have uid and gid 0 (they are `kzalloc`ed and never set). `rdev` equals the inode number.

## How it works

### Boot and mounting

`kinit` calls `blk_init`, which finds every virtio disk (up to `MAX_DISKS` = 4; with none, `kinit` panics), then `vfs_init` (`kernel/fs/vfs.c`):

1. `bcache_init` allocates 128 zeroed pages, links them on the LRU, and logs `buffer cache: 128 buffers of 4096 bytes`.
2. `blk_scan_volumes` reads each disk's GUID partition table ([07](07-devices-and-tty.md#volumes-gpt-partitions)): every partition becomes a volume, and a disk without a valid table is one whole-disk volume. The boot log lists them (`blk: disk0p1: 16 MiB "boot"`). The disk image has four efs partitions, each with an efs label equal to its GPT name: `boot` (16 MiB), `boot.old` (16 MiB), `root` (`FS_MB`, 64) and `home` (`HOME_MB`, 64), plus `swap` (`SWAP_MB`, 128), which is swap space ([02](02-memory.md#swap-swapc-swap_formath)), not a filesystem.
3. It chooses the root volume: `volume_labeled("root")` returns the first volume whose GPT name is `root`, else the first whose efs volume label is `root` (`efs_label` reads each volume's superblock through the buffer cache). If none is, `root_volume` takes the first efs volume that is not a boot slot (`is_boot_volume`: GPT name or efs label `boot` or `boot.old`), and failing that volume 0, so a bare unlabelled efs image attached alone still boots and the `boot` partition of a partitioned image is never mounted as `/`. The boot loader applies the same rule (`is_boot_vol`), so both agree on the root.
4. `vfs_mount_disk(&efs_type, "/", root)` records the volume in `sb->disk` and calls `efs_mount`:
   - It reads block 1 of that volume and checks `magic`, `bsize` and `version`; on a mismatch it fails with `-EINVAL`, and `vfs_init` panics with "cannot mount the root filesystem".
   - It sets `bhint = datastart`.
   - It calls `log_create`, which **replays a committed log** (see Recovery).
   - It calls `iget(sb, 1)` for the root.
   - It counts free blocks by scanning the bitmap (`efs_free_blocks`) and free inodes by scanning the inode table.
   
   The boot log names the volume: `mounted efs (disk0p3) on /`.
5. The volumes named `home`, `boot` and `boot.old` (when they exist and are not the root) are mounted the same way on `/home`, `/boot` and `/boot.old`. A failure only warns (`/home (disk0p4) not mounted: E`), and the root filesystem's own directory shows through.
6. `vfs_mount(&devfs_type, "/dev")` and `vfs_mount(&procfs_type, "/proc")` mount the synthetic filesystems (`vfs_mount` is `vfs_mount_disk` with disk 0, which they ignore).
   - `vfs_mount` resolves the mount point with `namei`, requires a directory that has nothing mounted on it, and keeps that reference in `sb->covered`.
   - It sets `covered->mounted = sb`.
   - If the directory is missing from the image, it only warns (`/dev not mounted (...); create /dev in the image`).
7. For each 9P device found by `p9_init` (which `kinit` runs before `vfs_init`), `vfs_mount_disk(&ninep_type, "/mnt/<tag>", i)` (the "disk" number is the 9P device number). The image has `/mnt/host/`, the tag `make run` uses; a share whose directory is missing only warns (`9p share "TAG" not mounted on /mnt/TAG: ...`).

Every block access in `efs.c` goes to its own superblock's volume (the `BREAD(bno)` macro is `bread(sb->disk, bno)`), and each mounted efs has its own `struct efs_log` on its own volume, with its own log area, transactions and recovery. The two filesystems' transactions are independent: an operation never spans them, since `rename` and `link` across mounts fail with `EXDEV`.

The `/` mount sets the global `root_inode`. The `mounts` list changes under the `mounts_lock` mutex, and `covered->mounted` (which lookups follow) under `icache_lock`.

**`mount(2)`** (`vfs_mount_named`, root only) turns the target into an absolute path (from the caller's working directory, with `.` and `..` resolved) and mounts by type: `efs` takes a volume by name or GPT label (`swap_find_volume`), refusing the swap volume and a volume mounted already (`EBUSY`) and one without an efs superblock (`EINVAL`); `devfs` and `proc` need no source; `9p` takes a share's tag. Anything else is `ENODEV`. The flags and data are ignored.

**`umount2(2)`** (`vfs_umount`, root only) needs the root of a mounted filesystem other than `/` (`EINVAL` or `EBUSY` otherwise):

1. Under `mounts_lock`, it writes back the filesystem's dirty pages (`pc_writeback(sb, 0, ...)`) and syncs it.
2. Under `icache_lock`, it looks for any of its inodes still referenced by anything but the mount and its own lookup: an open file, a working directory, a mapping, or a filesystem mounted inside it (which holds its mount point). Then it is `EBUSY`. Otherwise it clears `covered->mounted` under the same lock, so no lookup can enter the filesystem from then on (`cross_mount` reads the pointer and takes the root's reference under that lock).
3. It removes the mount from the list, drops its cached pages (`pc_drop_sb`), releases the root and the mount point, and calls `ops->unmount`: efs commits the log and frees `efs_info` (`log_destroy`); 9pfs frees its fid table. The buffer cache keeps the volume's blocks, which stay valid if it is mounted again.

### Buffer cache

`bread(disk, blockno)` calls `bget`:

1. Under `bc_lock` (a spinlock, IRQs off), it scans the LRU list for a buffer with this `disk` and `blockno` that is `valid` or referenced. It bumps `refcnt`, drops the spinlock, and sleeps on the buffer's mutex. This waits out another thread that is still reading the block in.
2. Otherwise it walks the LRU from the tail (least recently used) and takes the first buffer with `refcnt == 0 && pins == 0`. It sets `disk`, `blockno`, `valid = false` and `refcnt = 1`, then locks the buffer.
3. If no such buffer exists, it prints every held buffer with the code that took it (`dump_held`) and panics with "bcache: no free buffers (a missing brelse?)". This is deliberate: it turns a hang into a diagnosis.
4. Back in `bread`, if the buffer is not valid, `blk_rw` reads 8 sectors and the buffer is marked valid (and `error` cleared). On an I/O error it prints `bread: I/O error on diskD block N`, zeroes the data, sets `error` and leaves the buffer **invalid**, so the next `bread` tries the disk again. Callers check `b->error`: `log_write` refuses such a buffer, `efs_read`, `efs_write` and `read_inode` return `-EIO`, `balloc`, `bfree` and `efs_alloc_inode` skip it, and `free_ind` leaves the blocks an unreadable indirect block points to allocated (with an `fs_error`).

The other calls:

- `bwrite` writes the block through to its disk (`b->disk`). It panics unless the caller holds the buffer's mutex.
- `brelse` checks ownership, records `last_used`, unlocks, and when `refcnt` drops to 0 moves the buffer to the head of the LRU.
- `bpin` and `bunpin` adjust `pins` under `bc_lock`.

Statistics: `hits`, `misses` and `writes` (`bcache_print`).

### Transactions: begin, write, end

Every efs modification happens between `fs_begin_op(sb)` and `fs_end_op(sb)`, which map to `log_begin` and `log_end`. Inside the transaction, a modified buffer is passed to `log_write` instead of `bwrite`.

**`log_begin`** (`kernel/fs/log.c`):

- If `current->fs_op_depth` was already nonzero, the call is nested and returns at once. The outer operation's reservation covers it.
- Otherwise it clears `fs_op_blocks` and loops until `!committing && !syncing && n + (outstanding+1) × opmax ≤ 64`, then increments `outstanding`. While a `sync` is waiting (`syncing > 0`), no new top-level operation starts, so the running ones drain and the commit happens; nested operations never get here, so they are not held.
- While waiting it sleeps on `log->wq` with `wait_what = "log space"` (not interruptible).
- So with `opmax` = 17 at most 3 operations run at once, fewer when blocks are already pending.

**`log_write(b)`**:

- It panics if called outside a transaction ("log_write of block N outside a transaction (missing fs_begin_op?)").
- If the buffer has `error` set (zeros from a failed read), it reports `not logging block N: it could not be read` through `fs_error` and does nothing else, so the zeros are never written home.
- If `b->blockno` is already in `blocks[]`, the write is **absorbed**: nothing changes except the `absorbed` counter.
- Otherwise it appends the block number, counts it in `current->fs_op_blocks`, and pins the buffer, so the modified data cannot be evicted before it is installed.
- The first time any operation adds its `opmax + 1`th block, `fs_error` reports "an operation logged more than the N blocks it reserved" (with a backtrace, so the operation can be found). The operation carries on.
- If the transaction already holds 64 blocks it panics with "transaction too big: N blocks (an operation exceeded its M?)", where M is `opmax`. This is the last resort; the `opmax` report should have come first.

**`log_end`**:

- It decrements `fs_op_depth` and returns if the call was nested.
- It decrements `outstanding`.
- If other operations are still running, it wakes the waiters (space may have opened up) and returns. **The changes are not on disk yet.** They are committed together with the other operations (group commit).
- If this was the last operation, it sets `committing`, drops the spinlock, and calls `commit` with no locks held. Commit sleeps on disk I/O.
- Afterwards it clears `committing` and wakes the waiters.

### Commit, install and crash points

`commit` (`kernel/fs/log.c`), when `n > 0`:

```
0. if head_kept (an earlier install failed): write_head(0); blk_flush
1. for i in 0..n-1: copy cached home block blocks[i] -> log data block start+1+i; bwrite it
   blk_flush
   crash_point("after-log")
2. if nothing failed:
       write_head(n); blk_flush   header: magic, n, seq, blocks[0..n-1]   <- COMMIT POINT
3. if a log write, the header or a flush failed:
       fs_io_error("commit S: writing the log failed; installing N blocks without it")
       install_cached: bwrite each cached home block; bunpin     (not atomic)
                       a block whose write fails stays pinned and goes into keep[]
       blk_flush; write_head(0)
   else:
       crash_point("after-commit")
       install(n, blocks):  for each i: copy log block i -> home block; bwrite; bunpin
                            crash_point("mid-install") after block n/2
       failed home writes: kept pinned, into keep[]
       if an install write failed: fs_io_error; head_kept (a mount before the
                                   next commit replays the transaction)
       else: blk_flush; write_head(0)                              log empty
4. blocks = keep[], n = |keep| (carried into the next transaction, still pinned);
   statistics; trace(log_commit, seq, blocks, us); seq++
```

The header is one block, and the transaction counts as committed exactly when the header write with `n > 0` reaches the disk. If the power fails before that point, the log data blocks are garbage and are ignored. If it fails after, the transaction is replayed. `blk_flush` (a virtio-blk `FLUSH` request, [07](07-devices-and-tty.md)) makes the log blocks durable before the header is written, the header before the blocks go home, and the home blocks before the header is cleared. On a disk without a write cache it does nothing.

Every `bwrite` result is checked. If the log blocks or the header cannot be written, the transaction cannot be committed safely, so its blocks are written home straight from the cache instead: not atomic, but the changes are not lost. If a home block cannot be written, the header stays, so a mount before the next commit replays the transaction.

**Carried blocks.** A block that did not get home stays pinned, so its cached copy, the newest, is never dropped and re-read stale from home. It becomes the first entry of the next transaction (`log->n` starts at the number carried, which `log_begin`'s space check counts), and that commit logs and installs it again, along with whatever the new operations changed. Before overwriting the log area, that commit clears a kept header (step 0): a crash between there and its own commit point loses the carried blocks, a double fault the log does not cover. With no operation running nothing would commit them, so `log_sync_seq` commits itself when the log holds blocks, nothing is outstanding and no commit is running (`sync`, `fsync`, `mount -o remount,rw`, unmount). Recovery at mount carries blocks it could not install in the same way.

Each of these failures, and a change `log_write` drops because its block could not be read, goes through **`fs_io_error`** (`vfs.c`): it logs `efs I/O error on /: ...`, increments `sb->errors` and `sb->wb_errors`, and does what the `fs.errors=` boot option says (read each time):
- `remount-ro`, the default: sets `SB_RDONLY | SB_ERRORS_RO` in `sb->flags` and logs, the first time, `efs on /: remounting read-only after an I/O error (mount -o remount,rw / to allow changes again)`;
- `continue`: nothing more;
- `panic`: panics.

A read error alone (a lookup or `read` that fails with `EIO`) changes nothing on disk and does not make the filesystem read-only.

Every block is written twice, once to the log and once home. **Data blocks are journaled as well as metadata**: `efs_write` calls `log_write` on file data blocks.

A crash point is armed by the `fs.crash=after-log|after-commit|mid-install` boot option (read in `log_create`), or at run time by `efs_arm_crash` through the `SYS_debug` call `DBG_FSCRASH` (root only; `dbg fscrash POINT` in `eutils`). When armed, `crash_point` logs `fs.crash=<point>: simulating a power failure during commit N` and calls `platform_exit(3)`, which stops QEMU with exit status 3. Crash points apply only to the first efs log created (`the_log`, the root filesystem): `log_create` reads `fs.crash=` only for that one, and `efs_arm_crash` arms only it, so `/home` never simulates a power failure.

### Recovery

`log_create` reads the header:

- Bad magic: "log header has bad magic ...; not replaying".
- `n > 64`: "log header claims N blocks; not replaying".
- `n > 0`: it prints "recovering: replaying committed transaction SEQ (N blocks)" and calls `install(..., recovering=true)` (no unpinning, because nothing was pinned). If every block was written and `blk_flush` succeeds, it writes an empty header; otherwise it prints "recovery: some blocks could not be written home" and keeps the header for the next mount.

After that, `seq = lh.seq + 1`. Replay is idempotent: if the machine dies during replay, the header still says `n > 0` and the next mount replays again. `install` also checks the `mid-install` crash point during recovery, so booting with `fs.crash=mid-install` while a committed transaction is pending stops the machine in the middle of the replay.

### Allocation

**`balloc`** (`efs.c`):

1. Starting at `bhint` (read under `alloc_lock`), it scans the data area circularly, reading the bitmap block that covers each candidate (`bmapstart + bno/32768`). At a bitmap block that could not be read it gives up, as if the disk were full.
2. At the first clear bit it sets the bit and logs the bitmap block.
3. Under `alloc_lock` it advances `bhint` and decrements `nfree_blocks`. It then zeroes the new block through the log (`bzero_block`, so a new block never exposes old contents).
4. It returns the block number. On a full disk it returns 0 and warns "efs: out of disk blocks".

So each newly allocated block costs two log entries: the bitmap block (often absorbed) and the zeroed block. A data write that follows absorbs the second.

**`bfree`** checks that the block is inside the data area (otherwise `fs_error`), reports a double free with `fs_error`, clears the bit, logs the bitmap block, and increments `nfree_blocks` under `alloc_lock`. If the bitmap block could not be read it does nothing, and the block stays allocated.

**`efs_alloc_inode`** scans inodes 1..`ninodes`-1 for `type == EFS_T_FREE`, skipping inode blocks that could not be read. It clears the dinode, sets the type and the times, logs the block, decrements `nfree_inodes` under `alloc_lock`, and returns `iget(sb, ino)`. On failure it warns "efs: out of inodes". The VFS then sets `nlink`, `mode` and owner, and writes the inode (`vfs.c: create_in`).

### Reading and writing file data

**`efs_read(ip, dst, off, n, user)`**:

- It clips the read at `size`.
- Then, block by block, it calls `bmap(..., alloc=false)` and copies from the buffer, or from zeros for a hole.
- It is now called with a kernel destination: the page cache fills pages through it (`pc_get`), so its user-copy path is unused for efs files.
- A fault returns the bytes copied so far, or `-EFAULT`; a block that could not be read, the bytes so far or `-EIO`.

**`efs_write`**:

- It returns `-EFBIG` past `EFS_MAXFILE`.
- For each block it calls `bmap(..., alloc=true)`, which allocates the data block and any missing indirect blocks; `ind_get` logs the updated indirect block. It then copies the data in and logs the block.
- It stops early on a full disk, a fault, or a block that could not be read.
- It updates `size` and `mtime` and writes the inode.
- It returns the bytes written, or `-EIO`/`-ENOSPC`/`-EFAULT` if nothing was written.

**`file_write`** (`file.c`) splits a request into 16 KiB chunks. Each chunk is first copied from the user into a kernel bounce buffer, with no lock held (the user's buffer may be a file mapping or swapped out, and bringing it in takes `mm->lock` and possibly filesystem locks); then `pc_update` copies the bytes written into any cached pages of the file, so `read`, `write` and `mmap` agree. Each chunk is its own transaction: `fs_begin_op`, then `ilock`, then the write, then `iunlock`, then `fs_end_op`. With `O_APPEND`, `f->off` is reset to `ip->size` under the inode lock for every chunk.

Worst-case logged blocks for one chunk: 4 data blocks, the bitmap block(s), the single-indirect, the double-indirect and one inner indirect block, and the inode block. That is about 10, under the 16 reserved.

A large `write()` is therefore **not atomic** across chunks: a crash can leave a prefix of it on disk. Each 16 KiB chunk is atomic.

**`file_read`**: for efs files it goes through the page cache ([02](02-memory.md#the-page-cache-pagecachec)), a page at a time: under `ilock` it clips at `size`, gets the cached page (`pc_get`, which fills it from the file on a miss), and advances `f->off`; it then copies to the user with no lock held, holding only a reference on the page. If that copy faults, the offset stays advanced (an unlocked rollback could undo another reader's progress on a shared file description), and the call returns the bytes copied so far, or `-EFAULT` if there were none. Other filesystems (9pfs) read into a kernel bounce page under `ilock` and copy out after. A regular file read never starts a transaction.

**The page cache and the filesystem**: `O_TRUNC` (and truncation) calls `pc_truncate`; the final `iput` of an unlinked file calls `pc_drop_inode`; `sync`/`fsync` first write dirty mapped pages back (`pc_writeback`), then wait for the log.

### Truncate and freeing inodes

**`efs_truncate(ip, size)`**:

- `keep` = ⌈size / 4096⌉ blocks are kept. It frees the direct blocks from `keep` on.
- It calls `free_ind` on the single-indirect block (depth 1) and the double-indirect block (depth 2), with `from` relative to each region.
- `free_ind` frees the data blocks at or after `from` and zeroes their slots, logging the indirect block. A block it fully empties (`from == 0`) is freed too, without being changed or logged (`balloc` zeroes a block when it hands it out again). So freeing a large file logs only the bitmap blocks, the inode's block and at most two partly freed indirect blocks.
- It sets `size` and `mtime` and writes the inode.

First, the block where the data now ends (the smaller of the old and new sizes) is zeroed past that point and logged, so that a file cut short and grown again reads zeros, not the old bytes. Growing (`size` above the old size) frees nothing and leaves a hole, which reads as zeros.

It runs from `open(O_TRUNC)` (`vfs_open`), from `efs_free_inode`, and from `truncate(2)` and `ftruncate(2)` through **`vfs_truncate(ip, size)`**: regular files only (`EISDIR`, `EINVAL`), at most `EFS_MAXFILE` (`EFBIG`); in a transaction, it calls `ops->truncate`, then `pc_truncate` at the smaller size (drops cached pages past the end and zeroes the tail of a partial one), and sets `ctime`. `truncate(2)` needs write permission; `ftruncate(2)` a descriptor open for writing.

**Freeing an inode.** `iput` frees it on disk when dropping the **last** reference to a valid inode whose `nlink == 0`:

1. `iput` drops `icache_lock`.
2. It calls `fs_begin_op` (nested if the caller is already in a transaction).
3. It locks the inode and calls `free_inode`. For efs, `efs_free_inode` truncates to 0, sets `type = I_FREE` and `nlink = 0`, writes the inode, and increments `nfree_inodes`.
4. It sets `valid = false` before unlocking. The inode number is free on disk now, so `efs_alloc_inode` may hand it out again, and its `iget` can find this cached copy before the last reference is dropped; `ilock` then reads the new dinode instead of trusting the stale `I_FREE` copy.
5. It calls `fs_end_op`.

This gives Unix semantics for unlinking an open file: the data lives until the last `close`.

### Directories

All directory operations run with the directory's inode locked:

- **`dir_find`** reads the directory one 64-byte record at a time through `efs_read` and compares names with `strncmp(..., 60)`. Lookup is a linear scan.
- **`efs_link`**:
  1. It validates the name (`name_ok`: 1..59 bytes, no `/`), returning `-ENAMETOOLONG` or `-EINVAL`.
  2. It returns `-EEXIST` for a duplicate name.
  3. It reuses the first free slot, or appends at `size`, and writes the entry with `efs_write`.
- **`efs_unlink`** overwrites the entry with zeros.
- **`efs_readdir`** returns the next non-empty entry from byte offset `*off` with type `DT_UNKNOWN`. `do_getdents64` then `iget`s and locks each child to fill in `d_type`.

### Path lookup (`walk`)

`walk(path, how, name, err)` in `kernel/fs/vfs.c` (`namei` follows a final symbolic link, `namei_nofollow` doesn't, `nameiparent` stops at the last component's directory):

1. It starts at the process's `cwd` for a relative path, otherwise at `root_inode`. An empty path is `-ENOENT`.
2. For each component (`next_component`; one longer than 59 bytes is `-ENAMETOOLONG`):
   1. It locks the current inode. A non-directory gives `-ENOTDIR`. Without search permission (`vfs_permission(ip, X_OK)`) it returns `-EACCES`.
   2. In `parent` mode, if this was the last component, it copies the name out and returns the directory unlocked but referenced. The lookahead skips trailing slashes.
   3. `.` stays put.
   4. `..` at the root of a mounted filesystem continues from the covered directory in the parent filesystem; at `/` it stays at `/`.
   5. It looks up the name with `ops->lookup`; a missing name is `-ENOENT`.
   6. It `iget`s the result and unlocks the directory, so only one inode is locked at a time.
   7. If the result is a symbolic link, and either a slash follows it (more components, or a trailing slash) or the caller wants a final link followed (`W_FOLLOW`), it reads the target and puts it in place of the link in the path still to walk (a 2 × `PATH_MAX` buffer). An absolute target continues from `/`, a relative one from the directory that holds the link. More than `MAXSYMLINKS` (40) links in one lookup is `-ELOOP`; an empty target is `-ENOENT`.
   8. Otherwise it releases the directory and continues with the result, or with the root of the filesystem mounted on it (`cross_mount`).
3. If `parent` is set and the loop ran out (the path was `/` or only `.`), it returns `-EEXIST`. `vfs_unlink` turns that into `-EBUSY` for `rmdir` and `-EISDIR` for `unlink`, and `vfs_rename` into `-EBUSY`.
4. A path (as rewritten by links) that ends in a slash after a name (`trailing_slash`) must name a directory: anything else is `-ENOTDIR`. In `parent` mode the slash is the caller's business: `vfs_open` with `O_CREAT` gives `-EISDIR` for a new `name/`, `vfs_symlink` and `vfs_link` `-ENOENT`, `vfs_unlink` (not `rmdir`) resolves the path with `namei` (so `-ENOTDIR`, `-ENOENT`, or `-EISDIR` for a directory), and `vfs_rename` `-ENOTDIR` when the source is not a directory.

`..` after a link goes to the parent of where the link led (the physical parent), as in Linux. Only `AT_FDCWD` is accepted as `dirfd`: `get_path` in `file.c` returns `-EINVAL` for any other `dirfd` with a relative path.

### Permission checks

`vfs_permission(ip, mask)` uses the current process's effective uid and gid; kernel threads count as root. It calls `vfs_access(ip, mask, uid, gid)`, which does the check for given ids (`faccessat` passes the real ones).

- **uid 0:** everything is allowed, except executing a regular file that has no `x` bit at all.
- **Everyone else:** exactly one class of bits applies: owner if the euid matches, else group if the egid matches, else other. All bits in `mask & 7` must be present.

Supplementary groups and the sticky bit are not supported.

Where the checks happen:

| Operation | Check |
|---|---|
| each directory searched by `walk` | `X_OK` |
| `chdir` | `X_OK` on the directory itself |
| create (`vfs_open` with `O_CREAT`), `mkdir`, `unlink`, `link`, `rename` | `W_OK\|X_OK` on the parent; for `rename`, both parents |
| `open` | `R_OK` for `O_RDONLY`/`O_RDWR`; `W_OK` for `O_WRONLY`/`O_RDWR`, or whenever `O_TRUNC` is given |
| `open` of a device or `/proc` file | `-EACCES` for an access mode its `chr_ops` cannot serve (no `write` or no `read`) |
| `exec` (`kernel/proc/proc.c`) | `X_OK` on a regular file |
| `chmod` (`cred.c: chmod_inode`) | owner or root |
| `chown` | root only |
| `faccessat` | `vfs_access` with the real ids (POSIX `access`); `EINVAL` for a mode with bits other than `R_OK\|W_OK\|X_OK` |

### Opening and creating (`vfs_open`)

**With `O_CREAT`:**

1. `nameiparent`.
2. Lock `sb->ns_lock`, then `fs_begin_op`, then `ilock(dir)`.
3. Look up the name.
4. **If it exists:** release everything. Then `-EEXIST` with `O_EXCL`; otherwise re-resolve the full path with `namei` so that a mount point is crossed.
5. **If not:** check `W|X` on the directory, then `create_in`. If the filesystem has a `create` hook, `create_in` calls it with `mode & 07777 & ~umask` and returns its (locked) inode; otherwise:
   - `alloc_inode`, `ilock`, `nlink = 1`, `mode = mode & 07777 & ~umask`, uid and gid from the effective ids;
   - for a directory: link `.` and `..`, `nlink = 2`, and `parent->nlink++`;
   - `write_inode`, then link the name into the parent.
   - On failure it sets `nlink = 0` and `iunlockput`s, which frees the inode inside the same transaction.

**Without `O_CREAT`:** `namei` and `ilock`. With a `refresh` hook, the attributes are re-read (9pfs: `Tgetattr`) before the checks, so a file changed on the host is seen with its current size and mode; `vfs_stat` does the same.

**Then the common checks:**

- an invalid inode (`read_inode` failed) gives `-EIO`;
- a directory opened for writing gives `-EISDIR`;
- `O_DIRECTORY` on a non-directory gives `-ENOTDIR`;
- the permission checks from the table above;
- `chr_ops` capability checks.

**Then:**

- `O_TRUNC` on a non-empty regular file opened for writing calls `truncate(ip, 0)` in its own transaction. Note that this calls `fs_begin_op` while holding the inode lock (see Concurrency).
- It allocates the `struct file`, records the path, unlocks the inode (keeping the reference), and emits `trace(file_open, <last 24 bytes of path>)`.
- It calls `cops->open` if there is one. procfs generates its snapshot here; `/dev/tty` swaps in `tty_ops`.

### Namespace operations

All of these take `sb->ns_lock` and run as one transaction, so each is atomic across a crash.

- **`vfs_mkdir`**: `create_in(..., I_DIR, ...)`.
- **`vfs_unlink(path, want_dir)`**:
  - It rejects `.` and `..`.
  - `unlink_locked` locks the parent, looks up the name, checks `W|X`, and locks the child.
  - It returns `-EBUSY` for a mount point, `-ENOTDIR`/`-EISDIR` for a type mismatch, and `-ENOTEMPTY` for a directory with entries other than `.` and `..`.
  - With a `remove` hook the filesystem removes the name (and a server checks emptiness itself), and the child's `nlink` is decremented in memory. Otherwise it removes the entry. Removing a directory decrements the parent's `nlink` (for the child's `..`) and sets the child's `nlink` to 0; removing a file decrements its `nlink`.
  - Finally `iunlockput(child)` frees the inode if that was the last reference.
- **`vfs_link`**:
  - Both paths must be on the same filesystem (`-EXDEV`), and the target may not be a directory (`-EPERM`).
  - It increments `nlink` and writes the inode first, then adds the entry. If adding the entry fails, it undoes the increment.
- **`vfs_rename`**:
  1. It rejects `.` and `..` (`-EINVAL`) and paths on different filesystems (`-EXDEV`).
  2. It checks `W|X` on both parents.
  3. A directory moved under itself is `-EINVAL` (`is_ancestor` walks `..` from the new parent, at most 256 levels).
  4. Renaming one name of a file onto another name of the same file does nothing.
  5. An existing target must be a file, and so must the source (`-EISDIR`/`-ENOTDIR` otherwise); the target is removed with `unlink_locked`.
  6. It links the new name, then unlinks the old one. For a directory moved between parents it adjusts both parents' `nlink` and rewrites the directory's `..`.

  With a `rename` hook, steps 1–3 run and then the filesystem renames (replacing an existing target, as `rename(2)` does); steps 4–6 are skipped.

  It does not check whether the source is a mount point.
- **`vfs_getcwd`**: walks up from the directory. At each step it finds `..`, then scans the parent for an entry with the child's inode number, and prepends that name. It climbs out of mounts through `sb->covered`. Depth is limited to 64, and the result to `PATH_MAX`.

### Descriptor tables and file system calls (`file.c`)

- **Installing:** `fd_install_from` picks the lowest free slot at or after `start`; a full table gives `-EMFILE`.
  - `openat` sets `FD_CLOEXEC` from `O_CLOEXEC`.
  - `dup` takes the lowest free slot.
  - `fcntl(F_DUPFD / F_DUPFD_CLOEXEC)` takes the lowest free slot at or after the argument.
  - `dup3` replaces a slot (`-EINVAL` if `oldfd == newfd`, or for a flag other than `O_CLOEXEC`) and closes the old file.
- **`fcntl`** supports `F_GETFD`/`F_SETFD` (only `FD_CLOEXEC`), `F_GETFL`, and `F_SETFL`, which may change only `O_APPEND` and `O_NONBLOCK`. `O_NONBLOCK` is honoured by pipes (below), the tty (`tty_read`: `-EAGAIN` when nothing is readable) and sockets.
- **`fork`** (`files_fork`): dups every file and copies the flags and `idup(cwd)`. **`exec`** (`files_exec`): closes `FD_CLOEXEC` descriptors. **`exit`** (`files_close_all`): closes everything and drops `cwd`, clearing the `cwd` pointer under `proc_lock`.
- **`file_close`**: drops `refcnt` under `file_lock`. On the last reference it calls `cops->close` and `iput(ip)` (which may free an unlinked inode) and frees the file.
- **`lseek`**:
  - It returns `-ESPIPE` for files without an inode (pipes, sockets), pipes, and devices without a snapshot. That includes `/dev/null`, `/dev/zero`, the tty devices and `/dev/disk0`.
  - procfs files and `/dev/kmsg` (`priv` set) are seekable; `SEEK_END` uses the snapshot length.
  - Seeking past EOF is allowed, and a later write leaves a hole.
- **`fstat` / `fstatat`**: `vfs_stat` fills `struct stat`.
  - `st_mode` = mode | `S_IFDIR`/`S_IFCHR`/`S_IFREG`; `st_blocks` = ⌈size/512⌉ (0 for devices); `st_dev` is the mount's number, `sb->dev`, so (`st_dev`, `st_ino`) identifies a file across filesystems. Times are POSIX `struct timespec`s: `st_mtim` and `st_ctim` hold seconds and nanoseconds split from the inode's nanosecond `mtime`/`ctime`, and `st_mtime`/`st_ctime` are macros for their `tv_sec` (until this change they were `u64` nanosecond fields). efs keeps no access time, so `st_atim`/`st_atime` are macros for the modification time. Filesystems that keep no times (devfs, procfs) report the boot time (`boot_time_ns`, from the RTC minus the uptime).
  - A pipe gets `S_IFIFO|0600`, a socket (`cops == &sock_ops`) `S_IFSOCK|0600`. For a procfs snapshot, `st_size` is the snapshot's length.
- **`utimensat`** (88, `kernel/proc/cred.c: do_utimensat`), behind libc's `utimensat`, `futimens` and `touch`:
  - A NULL path means the open file `dirfd` (that is `futimens`); otherwise `dirfd` must be `AT_FDCWD` (`EINVAL`) and the path is looked up.
  - `times` NULL means now. Otherwise `times[0]` (access time) is ignored and `times[1]` gives the modification time: `UTIME_NOW`, `UTIME_OMIT` (change nothing), or an explicit time (`tv_nsec` must be in 0..999,999,999 and `tv_sec` ≥ 0, else `EINVAL`).
  - Permissions: root, or the owner, may do anything. Others may only set the time to now, and only with write permission through the group or other bits; an explicit time gives `EPERM`, a missing write permission `EACCES`. A filesystem without `write_inode` (devfs, procfs) gives `EPERM`.
  - It sets `mtime` and sets `ctime` to now, inside a transaction, and writes the inode. Like `chmod`, it begins the transaction before taking the inode lock (see Concurrency).
- **`getdents64`**: fills fixed 68-byte `struct dirent` records (`d_ino`, `d_type`, 3 bytes of padding, `d_name[60]`: a 59-byte name and its NUL; a static assertion keeps it larger than `EFS_NAMELEN`) and advances `f->off` after each record it copies. A `count` too small for one record gives `-EINVAL` when there is an entry to return (0 still means the end).
- **`chdir`**: requires a directory with search permission (`-ENOTDIR`, `-EACCES`) and swaps `p->cwd` under `proc_lock`.
- **`getcwd`**: returns the length including the NUL. `vfs_getcwd` climbs `..` to the root however deep (each level adds at least two bytes to a `PATH_MAX` buffer, so the climb ends with `-ERANGE` if the path does not fit), and gives `-ENOENT` when a parent does not list the directory (it was removed).
- **`symlinkat`**: `strncpy_from_user` already fails with `-ENAMETOOLONG` for a target of `PATH_MAX` bytes or more.
- **`mount`**: `vfs_mount_named` refuses `/` as the target (`-EBUSY`; the boot mounts `/` with `vfs_mount_disk`).
- **Read-only filesystems**: `sb->flags` holds `SB_RDONLY` (changes refused) and `SB_ERRORS_RO` (set with it by `fs_io_error`; shown as `ro,errors` in `/proc/mounts`). `fs_writable(sb)` (`fs.h`) gives `-EROFS` when `SB_RDONLY` is set; it is checked before the transaction in `open` of a non-directory, non-device inode for writing or `O_TRUNC`, `O_CREAT` of a new name, `write` (before each chunk, so a write in progress stops when the filesystem turns read-only), `truncate`, `mkdir`, `symlink`, `link`, `unlink`/`rmdir`, `rename`, `chmod`, `chown`, `utimensat`, and the page cache's `write_page` (a dirty mapped page stays dirty, to be written after `remount,rw`). Operations already running finish, and the last close of an unlinked file still frees it. `mount(2)` with `MS_RDONLY` mounts and then remounts read-only; `MS_REMOUNT` calls `vfs_remount(target, rdonly)`: going read-only writes back mapped pages, sets the flag, then syncs (so what was running meanwhile is committed); going read-write clears both flags and, after an I/O error, logs `efs on / is read-write again after I/O errors; check it (eudisk fsck)` and syncs, which commits carried blocks (and makes the filesystem read-only again if the disk still fails). `statfs` reports `ST_RDONLY`.
- **`sync` and `fsync`**: both first write back file pages dirtied through shared mappings (`pc_writeback`: all files for `sync`, the file for `fsync`). `sync` then calls `vfs_sync_all`, which calls the optional `fs_ops.sync` of every mount (the mount list only grows at boot, so it is walked without a lock); `fsync(fd)` is `vfs_fsync` (below; pipes and sockets: nothing). For efs, `efs_sync` is `log_sync`: if the log holds blocks or is committing, it increments `syncing` (which stops `log_begin` from starting new top-level operations), sleeps on the log's wait queue (`wait_what = "log commit"`) until `seq` passes its current value + 1, that is, until the next commit has finished, or until the log is idle and empty, then decrements `syncing` and wakes the queue. The wait is therefore bounded by the operations already running, not by a stream of new ones: with a shell loop appending to a file nonstop, `sync` takes about 44 ms. Calling `log_sync` inside a transaction panics (it would wait for its own commit). So every write that had returned before the call is on disk when it returns. (They used to do nothing, on the claim that every transaction is already on disk, which is false when an operation ends while others run: its blocks wait in the log until the last of them ends.) `reboot(2)` calls `vfs_sync_all` before restarting or powering off. 9pfs has no `sync`.

- **`fsync` per file** (`vfs_fsync`): the file's mapped pages (`pc_writeback`), then `fs_ops.fsync` if the filesystem has one, else `vfs_sync`. efs keeps in each inode `dirty_seq`, the transaction that last changed it: `efs_write`, `efs_write_inode` and `efs_truncate` set it to `log_seq` (the open transaction, stable while an operation runs). An inode dropped from the cache passes its `dirty_seq` to `sb->evicted_seq` (a maximum), and `efs_read_inode` starts from that, since the dropped copy may have changed in a transaction still open. `efs_fsync` is `log_sync_seq(log, dirty_seq)`: it returns at once if that transaction has committed (`dirty_seq < seq`), and otherwise waits as `log_sync` does (which is `log_sync_seq(log, ~0)`). A transaction holds every operation that ran with it, so other files' changes in it are committed too. 9pfs's `p9_fsync` sends `Tfsync` (datasync 0) on the node's I/O fid; a node never opened for I/O has nothing to flush.
- **Lost writes and `fsync`**: `struct file` records `sb->wb_errors` at open (`wb_seen`). When `vfs_fsync` finds the counter has moved, it updates `wb_seen` and returns `-EIO` (unless it already failed), so each file open when writes were lost hears about it once, as with Linux's errseq. A file opened afterwards does not.

### Pipes

`pipe_create` allocates the `struct pipe` and a page, plus two files that share it (`f->priv`), with `f->flags` `O_RDONLY` and `O_WRONLY`; `pipe2` installs them. `O_CLOEXEC` sets `FD_CLOEXEC` on both; `O_NONBLOCK` is added to both files' flags (as `fcntl(F_SETFL)` can later); any other flag is `-EINVAL`.

**`pipe_read`:**

- While the pipe is empty and writers remain, it releases the mutex and waits interruptibly on `rwait` (`"pipe read"`); a signal gives `-ERESTARTSYS`. With `O_NONBLOCK` it returns `-EAGAIN` instead of waiting.
- It then copies `min(n, buffered)` bytes, handling the wrap at 4096, and wakes `wwait`.
- An empty pipe with no writers returns 0 (EOF).

**`pipe_write`:**

- With no readers left it sends `SIGPIPE` and returns `-EPIPE` (or the partial count).
- When the pipe is full it wakes the readers and waits interruptibly on `wwait` (`"pipe write"`). With `O_NONBLOCK` it returns the count so far, or `-EAGAIN`; and a non-blocking write of at most `PIPE_BUF` (= `PIPE_SIZE`, 4096) bytes that does not fit in the free space writes nothing (`-EAGAIN`), as POSIX asks.
- It copies as much as fits and loops until all `n` bytes are written. Writes larger than the free space are therefore split, and **concurrent writers can interleave**.

**`pipe_close`:** decrements `readers` or `writers` under the mutex and wakes both queues. Then it decrements `ends` atomically **as its very last access to the pipe**; whoever reaches 0 unlinks the pipe from the list and frees it. This lets both ends close at the same time on different CPUs.

**`pipe_poll`:**
- read end: `POLLIN` if data is buffered, `POLLHUP` if there are no writers;
- write end: `POLLERR` if there are no readers, else `POLLOUT` if there is space.

### `ppoll`

`do_ppoll(fds, nfds, timeout, sigmask)` (`poll.c`):

1. It allows at most `POLL_MAX_FDS` = 64 descriptors and copies them in. A timeout becomes an `rdtime` deadline; a `NULL` timeout waits forever. The signal mask argument is ignored.
2. It allocates a `poll_table` with `POLL_MAX_WAITS` = 128 wait entries.
3. In a loop:
   1. `set_current_sleeping("poll")`.
   2. Each `file_poll` registers its wait queues through `poll_wait` and returns a mask. Disk files without `chr_ops.poll` report `POLLIN` and/or `POLLOUT` according to `readable`/`writable`. A bad fd reports `POLLNVAL`.
   3. `revents = mask & (events | POLLERR | POLLHUP | POLLNVAL)`.
   4. It stops if anything is ready, the deadline has passed, or a signal is pending (`-EINTR`).
   5. Otherwise `schedule_until(deadline)`, then it removes all wait entries and repeats.
4. It marks itself running, removes the entries, and copies `revents` back.

Because the thread is marked sleeping before any check, a wakeup between a check and the sleep is not lost. The rule this imposes is that **`chr_ops.poll` must not sleep**: no mutexes and no I/O. `pipe_poll` reads its fields without the lock for that reason.

### devfs

`dev_lookup` matches names in the `devs[]` table, and `dev_readdir` lists `.`, `..` and then inodes 2..9 in order, skipping missing disks. Files and their `chr_ops`:

- **`/dev/kmsg`**: `kmsg_open` copies the log ring (`log_ring_copy`, up to `LOG_BUF_SIZE`) into `f->priv`. Reads come from that snapshot.
- **`/dev/disk0`, `/dev/disk1`, `/dev/disk0p1`…**: `disk_rd` reads a page at a time from `f->off`: whole disks through `blk_disk_rw`, partitions through `blk_rw` on their volume, up to the disk's or volume's size. There is no write. `disk1` (inode 9) exists only when there is a second disk, and a partition node only for a volume that is a partition: `dev_lookup`, `dev_read_inode` and `dev_readdir` skip nodes whose device is missing. Disks 2 and 3 have no whole-disk node.
- **`/dev/tty`**: `ctty_open` fails with `-ENXIO` if the process has no controlling terminal. Otherwise it replaces `f->cops` with `tty_ops`. Its placeholder `read`/`write` exist only so `vfs_open`'s capability checks pass.

### procfs

**Opening a file** (`proc_open`):

1. Allocate a 64 KiB buffer (`SEQ_MAX`).
2. Take the global `gen_lock` mutex, point `seq_buf` at the buffer, and call the generator with `seq_print` as its `print` function. Output beyond 64 KiB − 1 is silently dropped.
3. Store the length in `f->priv_len`.

Reads (`proc_read`) and seeks then work on this snapshot, so a reader always sees one consistent snapshot.

**Generators:**

- **Global files**: the same print functions the monitor uses (`pmm_print`, `bcache_print`, `vfs_mounts_print`, ...). `uptime`, `loadavg` (`loadavg_print`: three averages, running/total threads, the last pid), `mounts` (`vfs_mounts_list`), `trace` (the last 200 events), `stat` (`uptime_ms`, `cpus`, a `cpuN idle_ms W user_ms X system_ms Y switches Z` line per CPU, `procs`, `procs_running`, `procs_blocked`) and `drop_caches` are local.
- **`/proc/net/*`**: generated with the network mutex `net_lock` held (`NET_GEN`).
- **`/proc/<pid>/*`** (`gen_pid`): generated with `proc_lock` held, so the process cannot be freed meanwhile.
  - `status`: pid, ppid, name, state, tid, waiting, switches, syscalls, RSS, ids, umask, process group, session, and signal masks plus caught and ignored signals; then the fields `ps` needs: `ustate` (the Unix state letter: R, S, D for an uninterruptible sleep, T, t for a tracing stop, Z), `start_ms` (start time, ms since boot), `cpu_ms` (CPU time including the current slice, `thread_cpu_ticks`), `vsz_kib` (sum of the VMAs), `tty` (`console` or `-`), `tpgid` (the terminal's foreground group), `psr` (the CPU it last ran on), and the memory fields `swap_kib`, `min_flt`, `maj_flt` and `cow` (pages copied on write).
  - `maps`: `mm_print`.
  - `fds`: first a `cwd <path>` line, then `files_print_fds`. The cwd path needs sleeping I/O, so it is resolved *before* taking `proc_lock`, using a reference taken with `idup`.
  - `stack`: the kernel backtrace (`thread_backtrace`).
  - `ustack`: the user backtrace from the saved trap frame.
  - `cmdline`: the arguments, NUL-separated (`proc.cmdline`, set by `do_exec`).

**Writable files.** A root file named in the `root_writers` table gets mode 0644 and `proc_rw_ops` (which adds `proc_write`); the others are 0444 with `proc_file_ops`, and a write is `EACCES`. `proc_write` copies at most 63 bytes and calls the file's writer; permission is the usual mode check, so only root can write. The one writable file is `drop_caches`: reading says what could be dropped, writing anything drops the clean, unused page cache (`pc_drop_all`, [02](02-memory.md#mincore-and-drop_caches)) and logs the count at debug level.

**Names** (`pr_lookup`):
- `self` maps to the caller's pid directory.
- A decimal name maps to that pid directory if `proc_exists`.
- `..` always maps to `/proc`.

**Listing** (`pr_readdir`): the global files, then `net`, then one directory per process (`proc_nth_pid(index)`). Processes that come and go between `getdents` calls can be skipped or listed twice. `self` is not listed.

A pid directory's `read_inode` fails with `-ENOENT` once the process is gone.

### 9pfs: host directories

`kernel/fs/ninep.c` mounts a directory of the Mac, shared by QEMU with `-fsdev local,id=ID,path=DIR,security_model=none -device virtio-9p-device,fsdev=ID,mount_tag=TAG`, on `/mnt/TAG`. It speaks 9P2000.L over the virtio-9p transport ([07](07-devices-and-tty.md#9p-transport-virtio_9pc)). The server is the host: names, permissions, owners and times are the Mac's, and programs on the Mac can change the files at any time.

**Mounting** (`p9_mount`): `Tversion` asking for `msize` 65536 and `9P2000.L` (a server `msize` below 32 KiB + 24 fails the mount with `EINVAL`), then `Tattach` with uname `root` and no numeric uid (QEMU's `security_model=none` decides: files are accessed as the user running QEMU). The root's fid becomes node 1.

**Nodes and fids.** 9P names a file by a 64-bit `qid.path`; the VFS by a 32-bit inode number. Every `qid.path` seen (in a walk, a create or a directory listing) gets a `struct node` with the next small number (the root is 1), found through a 256-bucket hash and a by-number table; nodes are **kept for the life of the mount**. A node holds:

- `fid`: walked to the file (`Twalk`), for `Tgetattr`/`Tsetattr` and as the base of further walks (0 until the file has been looked up);
- `ofid`: opened for I/O (`Tlopen`), made on the first read or write: read-write if the host allows, otherwise read-only (a later write then reopens and fails with `EACCES`). A file created here starts with one;
- `dfid` and a buffer: the directory opened for `Treaddir`, and the last batch of entries;
- the mode, owner and mtime last read or sent, so `write_inode` can send only changes.

A node's fids change only with its inode locked (the VFS holds the lock around lookup, read, write and readdir); the node table is under a spinlock (`fs->lock`). fids are numbered from 2 by a counter and never reused while the mount lives.

**Operations:**

| VFS operation | 9P |
|---|---|
| `lookup` | one `Twalk` of one name from the directory's fid; the path walk does this for every component (nothing is cached) |
| `read_inode`, `refresh` | `Tgetattr` (basic attributes): type (directory or not; everything else, symbolic links included, is a regular file), mode, uid, gid (truncated to 16 bits), nlink, size, mtime, ctime |
| `read`, `write` | `Tread`/`Twrite` in chunks of 32 KiB (`P9_IOCHUNK`) on the `ofid`; a short reply ends the call |
| `write_inode` | `Tsetattr` with only the changed mode, uid, gid or mtime (`chmod`, `chown`, `utimensat`); nothing if nothing changed |
| `truncate` | `Tsetattr` with the size |
| `readdir` | `Tlopen` of a clone of the directory's fid (once), then `Treaddir` batches of up to 8 KiB from an offset; entries are served from the buffered batch; names longer than `EFS_NAMELEN` (59) are skipped |
| `create` | `Tmkdir` for a directory; for a file, a clone of the directory's fid becomes the new open file with `Tlcreate` (`O_RDWR\|O_CREAT\|O_EXCL`), then a `Twalk` gives the node its `fid`; the group is the caller's effective gid |
| `remove` | `Tunlinkat` (with `AT_REMOVEDIR` for a directory) |
| `rename` | `Trenameat` |
| `link` | `Tlink` |
| `stat_fs` | the `mounts` line: tag, `msize`, inodes known, requests, error replies (`Rlerror`, mostly lookups of missing names) and failures (transport or protocol) |

Each request is one `p9_transact`: the message is built in a `kmalloc`ed buffer, sent with a tag from a global counter, and the reply checked for type (`Rlerror` gives `-errno` from the host, Linux numbers; a wrong type is `-EIO` and a warning). A node or fid the client has lost track of gives the new errno `ESTALE` (116, `lib/include/uapi/errno.h`).

**Permissions.** The VFS checks the guest's credentials against the host's owners and modes (the Mac's uid 501 and gid 20, say), so the guest's root can do anything, and `guest` (1000) only what the files' "other" bits allow. Then QEMU, running as the Mac user, applies the Mac's own permissions: guest root can do whatever that Mac user can, and no more.

### efs outside the kernel: the boot loader

The boot loader (`boot/eboot.c`, [01](01-boot-and-platform.md#0-the-boot-loader-bootebootc)) has its own read-only efs reader to load `/boot/kernel.elf`: superblock, path lookup through directory entries, direct, single- and double-indirect blocks, holes. It never writes, and does not follow symbolic links: `/boot/kernel.elf` must be a regular file. If the log header says a committed transaction is waiting to be installed (`n > 0`), it reads each block from its log copy when there is one, so it sees exactly what the kernel's recovery will install at mount. It reads the kernel from the `boot` partition (then `boot.old`), and on a bare image from the root volume, chosen by the same rule as `vfs_init` (named or labelled `root`, else the first efs volume that is not a boot slot, else the first).

### Host mkfs and fsck (`tools/mkfs/mkfs.c`)

**`mkfs [--label NAME] IMAGE SIZE_MB specs...`** builds the image in memory (`calloc`):

- It lays out the regions as above and marks the metadata blocks used. It writes the log header magic with `n = 0`, and copies `--label` into the superblock (`strncpy`, so up to 16 bytes; empty by default).
- It creates the root directory with `.` and `..`.
- Then it processes each spec:
  - `/path=hostfile`: a regular file, mode 0755 if the host file is executable, 0644 otherwise.
  - `/path=@/existing`: a hard link to a file listed earlier.
  - `/dir/[:mode[:uid[:gid]]]`: a directory, created with any missing parents.
- Blocks and inodes are allocated sequentially (`next_block`, `next_ino`).

The Makefile no longer calls mkfs for the images: `tools/eudisk` makes them ([11](11-build-and-testing.md#disk-image-contents-fs_files-in-the-makefile)). `build/fs.img` (the tests' image) and `disk.img` (what `make run` uses) are GPT disks with `boot`, `boot.old`, `root` and `home` efs partitions. The root partition gets the user programs (`/bin/*`; the `eutils` names are hard links), the configuration files in `/etc` (marked `+` in `FS_FILES`), `/dev/`, `/proc/`, `/tmp/:0777`, `/www/`, `/var/` with `run/` and `log/`, `/home/` and `/home/guest/:0755:1000:1000`, the mount points `/boot/` and `/boot.old/`, the toolchain and the sources; the home partition gets `/guest/:0755:1000:1000`; the kernel goes to `boot:/kernel.elf` and `boot.old:/kernel.elf`. mkfs is built on the same host efs library (`tools/efs`) and still makes bare efs images; `mkfs --check` checks every partition of a GPT image.

`/home` is now the home partition of the same disk, and `disk.img` is updated in place rather than rebuilt, so files there survive `make`; `home.img`, the old separate `/home` disk, is copied into a new `disk.img`'s home partition once (`eudisk copy`) and is no longer used.

**`mkfs --check IMAGE`** (`do_check`) exits with 0 if clean, 1 if it found errors, 2 for usage or I/O errors. It checks, in order:

1. The superblock: magic (fatal; the label, if any, is printed as `label NAME`), `bsize`, `size ≤` file size, `logstart == 2`, `inodestart == logstart + nlog`, and that the regions are ordered and `datastart < size`.
2. The log header: magic, `n ≤ 64`. A committed transaction only produces a *note* ("the kernel replays it at mount"); fsck does not replay it.
3. That every metadata block is marked used in the bitmap.
4. Root is a directory. A recursive `check_dir` (depth ≤ 64) checks:
   - the directory size is a multiple of 64;
   - names are NUL-terminated and non-empty;
   - entries point to allocated, in-range inodes;
   - `.` and `..` are correct;
   - no directory has two parents;
   - types are known (file, directory or symbolic link; a link's blocks are checked like a file's).

   It also counts references per inode.
5. Every allocated inode, through `check_blocks`: each pointer is in range and not used twice (`owner[]`), and every used block is marked in the bitmap. The size must be ≤ `EFS_MAXFILE`. Inodes with no references are orphans; otherwise `nlink` must equal the number of references.
6. Leaked blocks: marked used but owned by no inode.

`tests/host/test_fsck.py` checks a fresh image and seven corruptions: a used block marked free, a leaked block, a wrong `nlink`, a doubly used block, an orphan inode, a bad `..`, and a bad magic.

### Crash-recovery test scenario

`make test` runs `tools/run_tests.py` on a scratch copy of the image (`build/test-fs.img`). Every boot uses `panic=shutdown lockdep=panic`.

| Stage | Boot option | What `user/bin/utests.c: scenario` does | Then |
|---|---|---|---|
| kernel+user tests | `ktest utest` | the full suites; the last step writes `/persist.txt` | fsck must be clean and must have no pending log |
| persistence | `utest=persist-check` | the file must read "survives reboots" | — |
| crash after commit | `utest=crash-commit-write` | writes "part1", arms `after-commit`, appends "part2". QEMU must exit with status 3. | fsck: clean plus the note "log holds a committed transaction" |
| recovery replays | `utest=crash-commit-check` | the boot log must show "recovering: replaying"; the file must read `part1part2` | fsck clean, log empty |
| crash before commit | `utest=crash-log-write` | the same, with `after-log` | fsck clean, no pending log |
| recovery discards | `utest=crash-log-check` | the file must read `part1`; no replay | fsck clean |
| smp stress | `utest=stress` | `/bin/stress -j 8` | must have no "filesystem error", LOCKDEP or HUNG THREAD; fsck clean |

The `mid-install` point is not part of the scenario. Use it by hand.

## Concurrency and locking

**Locks:**

| Lock | Type | Protects |
|---|---|---|
| `sb->ns_lock` | mutex | serializes every namespace change on one filesystem (create, mkdir, unlink, link, rename) |
| log space (`log->outstanding`/`committing`) | wait queue, not a lock | admission to a transaction; commit excludes all operations |
| `inode->lock` | mutex | an inode's fields and contents (data blocks, directory entries) |
| `buf->lock` | mutex | a buffer's `data` while held |
| `bc_lock` | spinlock | LRU list, `refcnt`, `pins`, `disk`/`blockno`/`valid` during lookup, statistics |
| `icache_lock` | spinlock | the inode list and `refcnt` |
| `log->lock` | spinlock | log fields |
| `file_lock` | spinlock | `file.refcnt`; lets other CPUs read descriptor tables (`files_print_fds`) |
| `proc_lock` | spinlock (proc subsystem) | `p->cwd` swaps (`do_chdir`, `files_close_all`); held while procfs generates per-pid files |
| `pipe->lock` | mutex | ring positions and counts |
| `pipes_lock` | spinlock | the pipe list |
| `gen_lock` | mutex | procfs's single `seq_buf` (one generator at a time) |
| `net_lock` | mutex (net) | taken by `/proc/net` generators |

**Lock order.** `fs.h` documents it outermost first: `sb->ns_lock`, then inode locks (directory before entry), then buffer locks. In practice the transaction is begun **after** `ns_lock` and **before** inode locks in all namespace operations and in `file_write`:

```
ns_lock  ->  fs_begin_op (log space)  ->  inode lock(s) (dir, then entry)  ->  buffer lock(s)  ->  bc_lock / log->lock
```

- `walk`, `vfs_link`, `vfs_rename`, `is_ancestor` and `vfs_getcwd` hold at most one inode lock at a time.
- `create_in` and `unlink_locked` hold the directory and then the child.
- `iput`'s free path takes the inode lock inside a (possibly nested) transaction.

**No exceptions to the order.** `vfs_open` with `O_TRUNC`, `cred.c: chmod_inode`, `do_fchownat` and `do_utimensat` used to take `ilock` *before* `fs_begin_op`. Waiting for log space while holding an inode lock can deadlock with an operation that is already admitted and waits for that inode (a `file_write` that has begun and waits for `ilock`, while enough blocks are pending that the other operation cannot be admitted until that writer finishes). They now begin the transaction first; `vfs_open` drops the inode lock to do so and takes it again. lockdep does not see log space as a lock, so it could not have reported the old order; the hung-thread detector (mutex waits over 30 s) would have.

**Transactions and sleeping:**
- `commit` runs in the thread that ended the last operation, with no spinlocks held. It sleeps on disk I/O.
- New operations wait in `log_begin` (not interruptible) while a commit runs, and while a `log_sync` is waiting (`syncing`).
- A thread may nest operations. The depth is per thread (`fs_op_depth`), so a nested `iput` → `free_inode` joins the outer transaction.

**Buffers:**
- The `bc_lock` spinlock is dropped before sleeping on the buffer mutex.
- A buffer found mid-read (referenced, not yet valid) is safe to wait on, because the reader holds its mutex across `blk_rw`.
- Pinned buffers are never recycled, so up to 64 of the 128 buffers can be pinned by a transaction.

**Readers see uncommitted state.** Modifications are made directly in cached buffers. A reader (`file_read`, lookups) sees them before the commit, which is consistent because the cache is the authoritative copy and pinned buffers cannot be evicted.

**Allocation:**
- Bitmap test-and-set is atomic because it happens under the bitmap buffer's mutex.
- Inode allocation is atomic under the inode-block buffer's mutex, and creators also hold `ns_lock`.
- `bhint`, `nfree_blocks` and `nfree_inodes` are read and updated under the `alloc_lock` spinlock.

**Interrupt context.** None of this code runs in interrupt context. The block driver's completion interrupt only wakes the waiting thread. The spinlocks use `irqsave` and are held only briefly.

**Monitor and SMP safety:**
- `icache_print`, `pipes_print` and `files_print_fds` use `spin_lock_debug`. They can run from the stopped-world monitor even if the lock is held.
- `bcache_print` and `efs_stat_fs` read counters without locks and do no I/O.
- `files_print` reports only the cwd inode number, because resolving a path would sleep.
- Descriptor slots are always cleared *before* `file_close` takes `file_lock`. A reader holding `file_lock` therefore never sees a slot whose file is being freed (comment in `file.c`).

**`ppoll`** registers on wait queues while marked sleeping. `chr_ops.poll` implementations must not take mutexes.

## Interfaces

### Kernel functions used by other subsystems

| Function | Used by |
|---|---|
| `vfs_init` | `kinit` |
| `vfs_mount_disk(type, path, disk)`, `efs_label(disk, out)` | `vfs_init` (`vfs_mount` is the disk-0 form, used for devfs and procfs) |
| `namei`, `nameiparent`, `iget`, `idup`, `ilock`, `ilock_try`, `iunlock`, `iput`, `iunlockput` | `exec`, `cred.c`, procfs, tests |
| `vfs_open`, `file_read`, `file_write`, `file_dup`, `file_close`, `fd_install`, `fd_get` | sockets, exec, ktests |
| `vfs_read_all(path, &size, &err)` | `exec`: whole file into `kmalloc` memory, max 16 MiB, regular files only |
| `vfs_permission`, `vfs_stat`, `vfs_getcwd`, `fs_begin_op`/`fs_end_op` | `cred.c`, `proc.c`, procfs |
| `files_fork`, `files_exec`, `files_close_all` | `fork`, `exec`, `exit` |
| `poll_wait`, `file_poll` | socket and tty `poll` ops |
| `pipe_create`, `file_is_pipe` | `pipe2`, `lseek` |
| `efs_arm_crash` | `SYS_debug`/`DBG_FSCRASH` |
| `efs_free_blocks`, `efs_free_blocks_counter`, `bcache_busy`, `icache_busy` | ktests |
| `bcache_print`, `icache_print`, `vfs_mounts_print`, `pipes_print`, `files_print`, `files_print_fds` | monitor, procfs |
| `seq_print` | procfs generators (also declared for `/dev/kmsg`) |
| `fs_error(sb, fmt, ...)` | efs consistency reports |
| `fs_io_error(sb, fmt, ...)`, `fs_writable(sb)` | lost writes (the log); `EROFS` checks in the VFS, `cred.c`, `file_write` and the page cache |
| `vfs_fsync(f)`, `vfs_remount(target, rdonly)` | `fsync(2)`; `mount(2)` with `MS_RDONLY`/`MS_REMOUNT` |
| `log_seq`, `log_sync_seq` | efs's `dirty_seq` and `efs_fsync` |

### System calls

Numbers are Linux RISC-V (`lib/include/uapi/syscall.h`).

| # | Call | Implementation | Notes |
|---:|---|---|---|
| 17 | getcwd | `do_getcwd` | |
| 23 / 24 | dup / dup3 | `do_dup`, `do_dup3` | |
| 25 | fcntl | `do_fcntl` | `F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`/`F_SETFD`, `F_GETFL`/`F_SETFL` |
| 29 | ioctl | `do_ioctl` | `chr_ops.ioctl`, else `-ENOTTY` |
| 34 / 35 | mkdirat / unlinkat | `do_mkdirat`, `do_unlinkat` | `AT_REMOVEDIR` |
| 36 | symlinkat | `do_symlinkat` | `vfs_symlink`: an `I_LNK` inode, mode 0777, whose data is the target; efs only (`EPERM` elsewhere) |
| 37 / 38 | linkat / renameat | `do_linkat`, `do_renameat` | `AT_FDCWD` only (an absolute path with another `dirfd` also works). `linkat` links a symbolic link itself unless `AT_SYMLINK_FOLLOW` |
| 39 / 40 | umount2 / mount | `do_umount2`, `do_mount` | root only; see Boot and mounting |
| 43 / 44 | statfs / fstatfs | `do_statfs`, `do_fstatfs` | `vfs_statfs`: Linux's `struct statfs`; the type's magic number, 4096-byte blocks, `f_fsid` = `st_dev`; blocks and inodes from `ops->statfs` (efs: data blocks and the in-memory free counts; zeros elsewhere) |
| 45 / 46 | truncate / ftruncate | `do_truncate`, `do_ftruncate` | `vfs_truncate` |
| 78 | readlinkat | `do_readlinkat` | the target without a NUL, cut to the buffer size; `EINVAL` for something that isn't a link |
| 48 | faccessat | `cred.c: do_faccessat` | uses the effective ids |
| 49 | chdir | `do_chdir` | |
| 52 / 53 / 54 | fchmod / fchmodat / fchownat | `cred.c` | |
| 88 | utimensat | `cred.c: do_utimensat` | see below |
| 56 / 57 | openat / close | `do_openat`, `do_close` | `O_NOFOLLOW`: `ELOOP` if the last component is a link |
| 59 | pipe2 | `do_pipe2` | `O_CLOEXEC` only |
| 61 | getdents64 | `do_getdents64` | 64-byte `struct dirent` |
| 62 / 63 / 64 | lseek / read / write | | |
| 73 | ppoll | `do_ppoll` | sigmask ignored |
| 79 / 80 | fstatat / fstat | | `AT_SYMLINK_NOFOLLOW`: about a link itself (`lstat`); `S_IFLNK`, `st_size` = the target's length |
| 81 / 82 | sync / fsync | `do_sync`, `do_fsync` | wait for the next log commit (`log_sync`) of every filesystem / for the commit of the file's last transaction (`vfs_fsync`); `fsync` gives `EIO` once per file after lost writes |
| 502 | debug(`DBG_FSCRASH`, point) | `kernel/proc/syscall.c` | arms a crash point; also `DBG_FILES` prints the caller's table |

### Files

- **`/mnt/host`**: the Mac's directory under `make run` (9pfs).
- **`/dev`**: `console`, `tty`, `tty0`, `null`, `zero`, `kmsg`, `disk0`, and `disk1` when a second disk is attached.
- **`/proc`**: `meminfo`, `slabinfo`, `interrupts`, `threads`, `sched`, `procs`, `mounts` (Linux's format: `disk0p4 /home efs rw 0 0`), `fsinfo` (per mount: the error count, space, and efs log statistics), `loadavg`, `bcache`, `blk`, `icache`, `trace`, `virtio`, `uptime`, `pipes`, `tty`, `cpus`, `lockdep`, `profile`, `9p`, `vmstat`, `swaps`, `pagecache`, `asids`, `stat`, `drop_caches` (the only writable one).
- **`/proc/net`**: `dev`, `arp`, `tcp`, `udp`, `stats`.
- **Per process**: `/proc/<pid>/{status,maps,fds,stack,ustack,cmdline}` and `/proc/self`.

### Boot options

| Option | Effect |
|---|---|
| `fs.crash=after-log\|after-commit\|mid-install` | stop the machine (exit 3) at that point of the next commit |
| `log=vfs:debug`, `log=fs:...`, `log=blk:...` | message thresholds. `vfs.c`, `file.c`, `pipe.c`, `poll.c`, `devfs.c` and `procfs.c` log as `vfs`; `efs.c` and `log.c` as `fs`; `bcache.c` as `blk` |
| `trace=fs,blk` | trace groups for `file_open`, `log_commit`, `blk_submit` and `blk_done` |
| `hung=<s>` | report mutex waits (inode, buffer, `ns_lock`, pipe) longer than this |
| `utest=persist-check\|crash-commit-write\|...` | the multi-boot scenarios |

### Monitor commands

`mounts`, `bcache`, `icache`, `pipes`, `blk` (`blk_print` plus `virtio_print`), `files <pid>` and `tty`. None of them sleeps.

### User tools

- `dbg fscrash POINT` and `dbg files` (`eutils`).
- `make fsck`, which runs `build/tools/mkfs --check` on `build/fs.img` and on `disk.img` (every partition of a GPT image). `eudisk fsck` checks an image too.
- `eudisk` on the Mac lists, reads, writes and checks the images' files, and installs kernels ([11](11-build-and-testing.md)); `make gui` opens the Eudisk app on `disk.img`.

## Debugging and observability

**Space and log state:**
- `mounts` (monitor) or `cat /proc/fsinfo` shows, per mount, the error count.
- For efs it also shows:
  - blocks used and free, and inodes used and free (from the in-memory counters);
  - the log line: commits and `seq`, blocks logged and absorbed, the largest transaction, the average commit time in µs, operations in progress, pending blocks, blocks recovered at mount, and whether a crash point is armed.
- Many "ops in progress" together with a thread stuck in `"log space"` points to a transaction that never ended (a missing `fs_end_op`).

**Buffers:** `bcache` and `/proc/bcache` show buffers valid, referenced and pinned, the hit rate, and every held buffer with the symbolized site of its last `bread` and the lock holder. A buffer that stays referenced after an operation is a missing `brelse`. In GDB, `eu-bcache` shows the same from memory.

**Inodes:** `icache` and `/proc/icache` list every referenced inode: fs, ino, refs, type (`?` while not yet valid), nlink, size, and lock holder. Leaks show up as a growing list; the ktest `fs_ops_release_buffers_and_inodes` asserts that `icache_busy()` and `bcache_busy()` return to their baseline.

**Files and pipes:**
- `files <pid>` (monitor), `/proc/<pid>/fds` (includes the cwd path), `dbg files`, and GDB `eu-files PID`.
- `pipes` and `/proc/pipes` show buffered bytes, readers, writers and the total per pipe.

**Blocked threads:** `ps` and `/proc/<pid>/status` show `waiting`:
- `"log space"`: waiting in `log_begin`;
- `"disk I/O"`: in `blk_rw`;
- `"pipe read"` / `"pipe write"`;
- `"poll"`.

**Trace events:**
- `file_open` (last 24 bytes of the path) and `log_commit` (seq, blocks, µs), in group `fs`;
- `blk_submit` / `blk_done`, in group `blk`.

Export them to Perfetto as described in `DEBUGGING.md`.

**Offline:** `make fsck`. After a crash test, a "note: log holds a committed transaction" is expected; anything listed as `ERROR:` is a real inconsistency.

### Messages and what they mean

| Message | Meaning |
|---|---|
| `efs filesystem error on /: ...` with a backtrace (`fs_error`) | an on-disk inconsistency or I/O error found at run time; `sb->errors` is incremented. The variants are: freeing a block outside the data area, a double free, a block pointer outside the data area, an inode number out of range, "inode N is free but referenced (a stale directory entry?)", a directory short read, "not logging block N: it could not be read", "inode N: indirect block N unreadable; its blocks stay allocated", "an operation logged more than the N blocks it reserved", and the commit failures below. `make test` fails if this appears. |
| `efs I/O error on /: commit S: writing the log failed; installing N blocks without it` | a log or header write (or flush) failed; the blocks were written home without the log (not atomic) |
| `efs I/O error on /: commit S: N blocks could not be written home; the next commit tries again` | install writes failed; the blocks stay pinned and are carried into the next transaction (a mount before that replays the kept header) |
| `efs I/O error on /: not logging block N: it could not be read; the change is lost` | an operation changed a block whose read had failed |
| `efs on /: remounting read-only after an I/O error (...)` | the first lost write with `fs.errors=remount-ro`: changes now fail with `EROFS` |
| `efs on / is read-write again after I/O errors; check it (eudisk fsck)` | `mount -o remount,rw /` after an I/O error; carried blocks are committed now |
| `efs: N bitmap blocks; deleting a file spread over all of them may not fit the 64-block log` | at mount, on a filesystem larger than about 6 GiB: `opmax` is capped at 64 |
| `buffer cache exhausted ...` then panic `bcache: no free buffers (a missing brelse?)` | all 128 buffers are referenced or pinned; the held list says who took them |
| panic `bwrite/brelse of block N by a thread that does not hold the buffer` | a buffer used without `bread`, or released twice |
| panic `log_write of block N outside a transaction (missing fs_begin_op?)` | a modification without `fs_begin_op` |
| panic `transaction too big: N blocks (an operation exceeded its M?)` | one transaction modified more than 64 distinct blocks; an operation went past its `opmax` reservation |
| panic `log_end without log_begin` | unbalanced `fs_end_op` |
| panic `ilock of NULL/unreferenced inode`, `iput of inode N with refcnt R (double iput?)` | reference-count bugs |
| panic `file_close of 'path' with refcnt R (double close?)` | file reference bug |
| `bread: I/O error on diskD block N` | a disk read failed; the buffer reads as zeros, is not cached, and is never logged; the caller usually fails with `EIO` |
| `mounted efs (disk0p4) on /home` | the boot found a volume named `home` and mounted it (likewise `/`, `/boot`, `/boot.old`) |
| `/home (disk0p4) not mounted: E` | a volume is named `home` but `efs_mount` failed; `/home` is the root filesystem's directory |
| `blk: disk0p1: 16 MiB "boot"`, `disk1: … (whole disk)` | the volumes found at boot |
| `disk0: the primary GPT is damaged; using the backup` / `GPT … table: bad entries` | a damaged partition table |
| `efs: out of disk blocks` / `efs: out of inodes` | `ENOSPC` follows |
| `recovering: replaying committed transaction S (N blocks)` | a crash happened after a commit point; normal after crash tests |
| `recovery: some blocks could not be written home` | the replay failed part-way; the header is kept, so the next mount tries again |
| `log header has bad magic ...; not replaying` / `log header claims N blocks; not replaying` | a damaged log header; mounting continues without replay |
| `fs.crash=P: simulating a power failure during commit S` | an armed crash point fired (QEMU exit status 3) |
| `efs: not an efs filesystem` / `unsupported block size / version`, then panic `cannot mount the root filesystem` | wrong or damaged image |
| `mounted 9p on /mnt/host` | a 9P share was found and mounted |
| `9p share "TAG" not mounted on /mnt/TAG: E` | no `/mnt/TAG` directory in the image (`ENOENT`), or the server refused the session |
| `9p: reply type R to request type T` | a protocol error; counted as a failure in `mounts` |
| `/dev not mounted (...)` / `/proc not mounted (...)` | the image lacks the mount-point directory |

## Limitations and known issues

**Durability and the log:**
- Full data journaling: every modified block, file data included, reaches the disk twice (into the log, then home). On allocation, the zeroing and the data write absorb into one log entry, so a new block is not written a third time.
- Commits are synchronous and happen only when no operation is outstanding. A steady stream of overlapping operations delays the commit, and under concurrency `write()` can return before its data is durable; `sync`/`fsync` close that gap: they hold new operations back until the running ones finish and the commit happens. `fsync` waits only for the transaction that last changed the file, which also commits whatever else ran in it.
- A `write()` larger than 16 KiB is split into several transactions and is not atomic as a whole.
- I/O errors are handled, not recovered from: a block that cannot be read is skipped or fails the call with `EIO` (an unreadable bitmap or indirect block leaks the blocks it covers until fsck), and a commit whose log cannot be written goes home without the log, so a crash in the middle of that install can leave the transaction half applied. Blocks that never got home are retried by the next commit, but a crash before then (or between that commit's clearing of the kept header and its commit point) loses them. After a write error the filesystem turns read-only (`fs.errors=remount-ro`) until root remounts it read-write; there is no fsck in the guest to check it first, only `eudisk fsck` on the Mac.
- `opmax` is a reservation, not a limit: an operation that logs more is reported once (`fs_error`) and carries on, and only the 64-block log size panics. On a filesystem larger than about 6 GiB (more than 48 bitmap blocks) `opmax` is capped at 64, so one operation holds the whole log, and deleting a file spread over every bitmap block may not fit.

**Inode cache:**
- Unreferenced inodes are freed immediately, so every lookup re-reads dinodes.
- `iget` scans a linear list, and directory lookup is a linear scan of the directory.

**Missing features:**
- No `*at` system calls relative to a directory fd, no mount flags but `MS_RDONLY` and `MS_REMOUNT` (going read-only does not refuse while files are open for writing, as Linux does: their writes get `EROFS`; mounting an efs volume read-only still replays its log), no forced or lazy unmount (`umount2` ignores `MNT_FORCE` and `MNT_DETACH`), no atime.
- Symbolic links are efs only (9pfs shows the host's as regular files; devfs and procfs have none). `open(O_CREAT)` of a dangling link fails with `ENOENT` instead of creating the target. A link's own mode is always 0777 and `chmod`/`chown` follow it (there is no `lchown`).
- No access time: `utimensat` ignores `times[0]` and `stat` reports the modification time as `st_atime`.
- `utimensat` accepts only `AT_FDCWD` (or a NULL path with an fd) and ignores its flags, so `AT_SYMLINK_NOFOLLOW` sets the target's time, not the link's.
- `st_dev` is a mount sequence number, not derived from the disk: it can change between boots if the set of mounts changes (for example `/home` attached or not), and a failed mount still uses up a number.
- Ids are 16 bits; there is no sticky bit.
- `faccessat` (system call 48) has no flags argument, so there is no `AT_EACCESS`; Linux's `faccessat2` is missing. Path search during `faccessat` still uses the effective ids.

**Limits:**
- 32 descriptors per process. `PATH_MAX` 256. Names up to 59 bytes (`struct dirent.d_name` holds 60 with the NUL).
- The inode count is fixed when mkfs makes the disk (one per 32 KiB, at least 1024). A 64-block log per filesystem.
- Up to four disks (`MAX_DISKS`) and 16 volumes (`MAX_VOLUMES`), of which four are mounted at boot, by name: `root` (or the first non-boot efs volume, else volume 0) on `/`, and `home`, `boot`, `boot.old` on their directories; others with `mount(2)`. Only disks 0 and 1 have whole-disk `/dev` nodes (and their partitions `disk0p1`, ...). If two volumes carry the same name, the lower-numbered one wins silently. The kernel uses the backup GPT when the primary is damaged, but never repairs the primary.
- All volumes share the 128 buffers of the cache.
- Directories never shrink.

**Pipes:**
- Blocking writes of at most 4096 bytes are not atomic with respect to other writers (no `PIPE_BUF` guarantee; non-blocking ones are).
- A zero-length `read` on an empty pipe that still has writers blocks.

**`ppoll`:**
- The signal mask argument is ignored.
- At most 64 descriptors.
- Wait registrations beyond 128 are silently dropped, which would lose wakeups.

**9pfs:**
- **Nothing is reclaimed**: nodes, and the fids they hold on the server, live until the mount goes away (never), so walking a huge tree uses kernel memory and server fids without bound. Every file seen in a listing gets a node.
- **No caching**: every path component is a `Twalk` and every `stat` and `open` a `Tgetattr`, so a long path costs one round trip per component. A file deleted on the Mac fails `open` with ENOENT (or ESTALE); `stat` keeps showing its last attributes. A directory's buffered `Treaddir` batch is dropped whenever a listing restarts at offset 0 and after every create, remove, link and rename in it.
- **Host types and names**: symbolic links, devices, FIFOs and sockets appear as regular files (the type is only "directory or not"); names longer than 59 bytes are skipped in listings (and cannot be looked up through a listing's name); uids and gids above 65535 are truncated.
- **`fsync` only**: `fsync` sends `Tfsync`, but 9pfs has no `sync` operation, so `sync(2)` does not reach the share; a node never opened for I/O sends nothing.
- At boot, only tags whose `/mnt/TAG` exists in the image (`host`) are mounted; `mount -t 9p TAG DIR` mounts one elsewhere, and `umount` lets it go (its fids are not clunked).

**procfs:**
- Output is truncated at 64 KiB with no indication.
- All generation is serialized by one mutex, and generating `/proc/<pid>/fds` does disk I/O under it.
- The process list in `readdir` can skip or repeat entries when processes come and go.

**devfs:**
- `/dev/disk0` cannot be seeked (`lseek` gives `ESPIPE` because it has no snapshot), so it can only be read sequentially from offset 0.
- `disk_rd` returns `-EIO` for a zero-length read and for a user-copy fault.

**fsck:**
- It does not replay or examine a committed log, and it does not check the contents of the log data blocks.
- It accepts any `nlog` and `ninodes` without checking that they fit their regions.
- Its `dir_find` (mkfs side) handles only direct and single-indirect directory blocks.

**Mount-time validation:** `efs_mount` checks only magic, block size and version. A damaged superblock with bad region boundaries is trusted. This now matters more, since `disk.img` persists across kernel changes.

## Potential improvements

1. **Read-only on I/O errors**: done; `fs_io_error` makes the filesystem read-only (`fs.errors=`), `mount -o remount,rw` undoes it, and blocks that did not get home are carried into the next commit (see Commit, install and crash points).
2. **Restore a single lock order for transactions**: done; `vfs_open` (`O_TRUNC`), `chmod_inode`, `do_fchownat` and `do_utimensat` now call `fs_begin_op` before `ilock` (see Concurrency).
3. **Fix the use after free in `vfs_read_all`**: done; it reads `ip->type` before `iunlockput`.
4. **Free large files in several transactions**: truncate in steps, or keep an orphan list as ext3 does, so deleting a huge file on a very large filesystem cannot outgrow the log. Impact: low. Effort: medium.
5. **Finer `fsync`**: done; `dirty_seq` per inode and `log_sync_seq`, `EIO` after lost writes, and `Tfsync` for 9pfs.
6. **Ordered-mode journaling for file data**: write data blocks to their home locations before the commit instead of logging them. Only metadata (bitmap, inodes, indirect blocks, directories) would go through the log. This halves write traffic for bulk writes, lets one transaction carry much more file data than 16 KiB, and stops large writes from consuming log space. Impact: high. Effort: large.
7. **Keep unreferenced inodes cached and hash lookups**:
   - Retain inodes with `refcnt == 0` on an LRU instead of `kfree`ing them in `iput`.
   - Hash `icache` and `bget` by (sb, ino) and blockno instead of scanning lists under a spinlock with IRQs off.

   Path lookups currently re-read every dinode. Impact: medium. Effort: medium.
8. **Validate the superblock and log geometry at mount**:
    - In `efs_mount`, check `nlog == EFS_LOGSIZE + 1`, that `ninodes` fits in `bmapstart - inodestart` blocks, that the bitmap covers `size`, region ordering, and `size ≤ blk_capacity()/8`.
    - Add the same checks to fsck, and let fsck optionally replay (or at least validate) a committed log.

    Impact: medium. Effort: small.
9. **Pipe semantics**:
    - Honor `O_NONBLOCK`, both from `pipe2` flags and from `F_SETFL`, returning `-EAGAIN`: done.
    - Return 0 immediately for zero-length reads.
    - Make blocking writes of ≤ `PIPE_SIZE` bytes atomic by waiting until the whole write fits (non-blocking ones are).

    Programs like shells and `select` loops depend on these. Impact: medium. Effort: small.
10. **Fix the `getdents64` name truncation**: done; `struct dirent.d_name` is 60 bytes.
11. **Harden `vfs_getcwd`**: done; it climbs to the root however deep and does not touch `de` unless an entry was found.
12. **9pfs follow-ups**: reclaim nodes and clunk their fids when their inodes are freed; a short-lived attribute and dentry cache to cut the round trips; map host uids to guest uids (or present the share as owned by one guest user); symbolic links (`Treadlink`, `Tsymlink`); names longer than 59 bytes. Impact: medium. Effort: medium.
13. **A mount table instead of fixed names**: read `/etc/fstab` (label → path) from the root filesystem in `vfs_init`, or add a `mount` system call taking a disk number or label; and give every disk a `/dev/diskN` node. Impact: medium. Effort: medium.
14. **Better observability for the log**:
    - Expose the per-transaction block high-water mark per operation type, and the time threads spend in `"log space"`.
    - Add a trace event for `log_begin` waits.
    - Have `eu-files` in `tools/gdb/eunuchs.py` handle `f->ip == NULL` (pipes and sockets) instead of dereferencing it.

    This makes log stalls and transaction growth visible without a debugger. Impact: low. Effort: small.
