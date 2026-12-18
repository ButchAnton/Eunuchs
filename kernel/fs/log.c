/*
 * Write-ahead log (redo log) for efs, after xv6.
 *
 * A file system operation brackets its changes with log_begin/log_end and
 * records every modified buffer with log_write (instead of writing it). When
 * the last concurrent operation ends, the transaction commits:
 *   1. write the modified blocks into the log area
 *   2. write the log header with their home locations  <- commit point
 *   3. copy them to their home locations
 *   4. clear the header
 * After a crash, mount replays a committed log (step 3). Either all of a
 * transaction's changes reach the disk or none do.
 *
 * Operations nest per thread (an iput that frees an inode inside another
 * operation joins it). log_write outside an operation is a bug and panics.
 *
 * Each operation reserves room for `opmax` blocks: 16, plus one per block of
 * the free-block bitmap, since freeing a large file can touch every bitmap
 * block. log_write counts the blocks an operation adds, and one that goes
 * past its reservation is reported (with a backtrace) rather than left to
 * overflow the log later in someone else's operation.
 *
 * I/O errors: a block that could not be read is never logged; a failed
 * write to the log area means the transaction cannot be committed safely,
 * so its blocks are written home without it (and the filesystem error is
 * counted); a failed write home leaves the header in place, so the next
 * mount replays the transaction. A block whose write home failed stays
 * pinned in the cache (so it is never re-read stale from home) and is carried
 * into the next transaction, which logs and installs it again; that commit
 * clears the kept header first, since it overwrites the log area. With no
 * operation running, log_sync commits carried blocks itself (sync, remount,
 * unmount). The device's write cache is flushed after
 * the log blocks, after the header and after installing. Each of these
 * failures, and a change dropped because its block could not be read, goes
 * through fs_io_error: fsync reports it, and by default (fs.errors=) the
 * filesystem turns read-only so a failing disk is not written further.
 *
 * fsync waits only for the transaction that last changed the file
 * (ip->dirty_seq, set by efs while the transaction is open): a file whose
 * changes are already committed returns at once.
 *
 * Testing recovery: boot with fs.crash=after-log, after-commit or mid-install
 * to stop the machine (as if the power failed) at that point of the next
 * commit; the next boot must recover. `log` stats: /proc/mounts, `mounts`.
 */
#define LOG_SUBSYS SUBSYS_FS
#include <debug.h>
#include <fs.h>
#include <kstring.h>
#include <mm.h>
#include <platform.h>
#include <printk.h>
#include <riscv.h>
#include <trace.h>
#include <uapi/errno.h>
#include <virtio.h>

#define MAXOPBLOCKS 16          /* most blocks one operation may log, before the bitmap */

struct efs_log {
    spinlock_t lock;
    struct super_block *sb;
    u32 opmax;                  /* blocks reserved per operation */
    u32 size;                   /* log blocks used: EFS_LOGSIZE, or fewer (fs.logsize=) */
    bool warned;
    struct waitqueue wq;
    u32 disk;
    u32 start;                  /* header block; data blocks follow */
    int outstanding;            /* operations in progress */
    bool committing;
    int syncing;                /* log_sync callers: new operations wait for the commit */
    u32 n;                      /* blocks in the current transaction */
    bool head_kept;             /* the header on disk still names a transaction (failed install) */
    u32 blocks[EFS_LOGSIZE];
    u64 seq;
    const char *crash_at;
    /* statistics */
    u64 commits, logged, absorbed, recovered, max_n, commit_ticks;
};

static void read_head(struct efs_log *log, struct efs_logheader *out)
{
    struct buf *b = bread(log->disk, log->start);
    memcpy(out, b->data, sizeof(*out));
    brelse(b);
}

static int write_head(struct efs_log *log, u32 n)
{
    struct buf *b = bread(log->disk, log->start);
    struct efs_logheader *lh = (struct efs_logheader *)b->data;
    lh->magic = EFS_LOG_MAGIC;
    lh->n = n;
    lh->seq = log->seq;
    memcpy(lh->blocks, log->blocks, n * sizeof(u32));
    int err = bwrite(b);
    brelse(b);
    return err;
}

static void crash_point(struct efs_log *log, const char *where)
{
    if (log->crash_at && !strcmp(log->crash_at, where)) {
        pr_warn("fs.crash=%s: simulating a power failure during commit %lu\n", where,
                (unsigned long)log->seq);
        platform_exit(3);
    }
}

/* Copy committed blocks from the log to their home locations; the number
   of writes that failed. Blocks whose cached copy is right but could not be
   written home go into keep[] (still pinned) to be carried over. */
static int install(struct efs_log *log, u32 n, const u32 *blocks, bool recovering, u32 *keep,
                   u32 *nkeep)
{
    int failed = 0;
    for (u32 i = 0; i < n; i++) {
        struct buf *from = bread(log->disk, log->start + 1 + i);
        struct buf *to = bread(log->disk, blocks[i]);
        bool ok = false, have = !recovering;    /* committing: the pinned cache copy is right */
        if (!from->error) {
            memcpy(to->data, from->data, EFS_BSIZE);
            to->valid = true;
            to->error = false;
            have = true;
            ok = bwrite(to) == 0;
        }
        if (!ok) {
            failed++;
            if (have) {
                if (recovering)
                    bpin(to);
                keep[(*nkeep)++] = blocks[i];
            }
        } else if (!recovering) {
            bunpin(to);
        }
        brelse(from);
        brelse(to);
        if (i == n / 2)
            crash_point(log, "mid-install");
    }
    return failed;
}

/* Install straight from the cache, without the log (it could not be
   written): not atomic, but the changes are not lost. */
static int install_cached(struct efs_log *log, u32 *keep, u32 *nkeep)
{
    int failed = 0;
    for (u32 i = 0; i < log->n; i++) {
        struct buf *b = bread(log->disk, log->blocks[i]);
        if (bwrite(b) != 0) {
            failed++;
            keep[(*nkeep)++] = log->blocks[i];
        } else {
            bunpin(b);
        }
        brelse(b);
    }
    return failed;
}

static void commit(struct efs_log *log)
{
    if (!log->n)
        return;
    u64 t0 = rdtime();
    int err = 0;
    u32 keep[EFS_LOGSIZE], nkeep = 0;
    if (log->head_kept) {
        /* the log area is about to be overwritten: the old transaction's
           blocks that never got home are in this one (carried) */
        write_head(log, 0);
        blk_flush((int)log->disk);
        log->head_kept = false;
    }
    for (u32 i = 0; i < log->n; i++) {             /* 1. blocks into the log */
        struct buf *to = bread(log->disk, log->start + 1 + i);
        struct buf *from = bread(log->disk, log->blocks[i]);
        memcpy(to->data, from->data, EFS_BSIZE);
        to->valid = true;               /* whatever was there, it is this now */
        to->error = false;
        err |= bwrite(to);
        brelse(from);
        brelse(to);
    }
    err |= blk_flush((int)log->disk);
    crash_point(log, "after-log");
    if (!err)
        err = write_head(log, log->n) | blk_flush((int)log->disk);   /* 2. commit point */
    u32 n = log->n;
    if (err) {
        fs_io_error(log->sb, "commit %lu: writing the log failed; installing %u blocks without it",
                    (unsigned long)log->seq, n);
        if (install_cached(log, keep, &nkeep))
            fs_io_error(log->sb, "commit %lu: %u blocks could not be written home; "
                        "the next commit tries again", (unsigned long)log->seq, nkeep);
        blk_flush((int)log->disk);
        write_head(log, 0);
    } else {
        crash_point(log, "after-commit");
        if (install(log, n, log->blocks, false, keep, &nkeep)) {  /* 3. home locations */
            /* the header stays (a mount replays it) until the next commit,
               which carries the blocks that did not get home */
            log->head_kept = true;
            fs_io_error(log->sb, "commit %lu: %u blocks could not be written home; "
                        "the next commit tries again", (unsigned long)log->seq, nkeep);
        } else {
            blk_flush((int)log->disk);
            write_head(log, 0);                     /* 4. done */
        }
    }
    memcpy(log->blocks, keep, nkeep * sizeof(u32));    /* carried over, still pinned */
    log->n = nkeep;
    u64 dt = rdtime() - t0;
    log->commits++;
    log->logged += n;
    log->commit_ticks += dt;
    if (n > log->max_n)
        log->max_n = n;
    trace(log_commit, log->seq, n, dt * 1000000 / platform.timebase);
    log->seq++;
}

static struct efs_log *the_log;     /* the root filesystem's (for crash testing) */

int efs_arm_crash(const char *point)
{
    if (strcmp(point, "after-log") && strcmp(point, "after-commit") && strcmp(point, "mid-install"))
        return -EINVAL;
    if (!the_log)
        return -ENODEV;
    the_log->crash_at = point;
    pr_warn("crash point '%s' armed for the next commit\n", point);
    return 0;
}

struct efs_log *log_create(struct super_block *sb, const struct efs_super *esb)
{
    struct efs_log *log = kzalloc(sizeof(*log));
    spin_init(&log->lock, "efs-log");
    log->sb = sb;
    u32 bitmap = (esb->size + EFS_BSIZE * 8 - 1) / (EFS_BSIZE * 8);
    log->opmax = MAXOPBLOCKS + bitmap;
    if (log->opmax > EFS_LOGSIZE) {
        pr_warn("efs: %u bitmap blocks; deleting a file spread over all of them may not fit "
                "the %d-block log\n", bitmap, EFS_LOGSIZE);
        log->opmax = EFS_LOGSIZE;
    }
    /* fs.logsize=N uses only N of the log's blocks (at least one operation's
       worth): operations wait for room and commits come often, which tests
       the paths a full log takes. */
    log->size = EFS_LOGSIZE;
    const char *ls = cmdline_get("fs.logsize");
    if (ls && *ls) {
        u32 n = (u32)kstrtoul(ls, NULL, 0);
        log->size = MAX(MIN(n, (u32)EFS_LOGSIZE), log->opmax);
        pr_info("efs: using %u of the %d log blocks (fs.logsize=)\n", log->size, EFS_LOGSIZE);
    }
    waitqueue_init(&log->wq, "log-space");
    log->disk = sb->disk;
    log->start = esb->logstart;
    if (!the_log)                       /* crash testing applies to the root filesystem */
        log->crash_at = cmdline_get("fs.crash");

    struct efs_logheader lh;
    read_head(log, &lh);
    if (lh.magic != EFS_LOG_MAGIC) {
        pr_err("log header has bad magic %#x; not replaying\n", lh.magic);
    } else if (lh.n > EFS_LOGSIZE) {
        pr_err("log header claims %u blocks; not replaying\n", lh.n);
    } else if (lh.n) {
        pr_warn("recovering: replaying committed transaction %lu (%u blocks)\n",
                (unsigned long)lh.seq, lh.n);
        log->recovered = lh.n;
        log->seq = lh.seq;
        u32 nkeep = 0;
        if (install(log, lh.n, lh.blocks, true, log->blocks, &nkeep) == 0 &&
            blk_flush((int)log->disk) == 0) {
            write_head(log, 0);
        } else {
            log->n = nkeep;                 /* carried into the first commit */
            log->head_kept = true;
            fs_io_error(sb, "recovery: some blocks could not be written home");
        }
    }
    log->seq = lh.seq + 1;
    if (log->crash_at)
        pr_warn("fs.crash=%s armed: the next commit will stop the machine\n", log->crash_at);
    if (!the_log)
        the_log = log;
    return log;
}

void log_begin(struct efs_log *log)
{
    struct thread *t = current;
    if (t->fs_op_depth++)
        return;                             /* nested: already reserved */
    t->fs_op_blocks = 0;
    for (;;) {
        unsigned long flags = spin_lock_irqsave(&log->lock);
        if (!log->committing && !log->syncing &&
            log->n + (log->outstanding + 1) * log->opmax <= log->size) {
            log->outstanding++;
            spin_unlock_irqrestore(&log->lock, flags);
            return;
        }
        spin_unlock_irqrestore(&log->lock, flags);
        t->wait_what = "log space";
        wait_event(&log->wq, !log->committing && !log->syncing &&
                   log->n + (log->outstanding + 1) * log->opmax <= log->size);
    }
}

void log_end(struct efs_log *log)
{
    struct thread *t = current;
    if (t->fs_op_depth <= 0)
        panic("log_end without log_begin");
    if (--t->fs_op_depth)
        return;
    bool do_commit = false;
    unsigned long flags = spin_lock_irqsave(&log->lock);
    log->outstanding--;
    if (log->outstanding == 0) {
        log->committing = true;
        do_commit = true;
    }
    spin_unlock_irqrestore(&log->lock, flags);
    if (!do_commit) {
        wake_up(&log->wq);                  /* more space may be reservable */
        return;
    }
    commit(log);                            /* sleeps on disk I/O: no locks held */
    flags = spin_lock_irqsave(&log->lock);
    log->committing = false;
    spin_unlock_irqrestore(&log->lock, flags);
    wake_up(&log->wq);
}

/*
 * Wait until every operation that has finished is on disk (sync, fsync,
 * reboot). A finished operation's blocks wait in the log until the last of
 * the operations running with it ends and commits them all; that commit
 * (seq moving past its value now) is the one to wait for. Meanwhile no new
 * operation starts (log_begin waits while `syncing`), so the ones running
 * drain and the commit comes even under a steady stream of writers.
 */
void log_sync(struct efs_log *log)
{
    log_sync_seq(log, ~0ULL);
}

/* The transaction operations join now (stable while one is running). */
u64 log_seq(struct efs_log *log)
{
    return __atomic_load_n(&log->seq, __ATOMIC_RELAXED);
}

/*
 * log_sync for one file: wait only if transaction `seq` (the one that last
 * changed it) is still open or committing; ~0 means whatever is pending.
 */
void log_sync_seq(struct efs_log *log, u64 seq)
{
    if (current->fs_op_depth)
        panic("log_sync inside a transaction: it would wait for its own commit");
    unsigned long flags = spin_lock_irqsave(&log->lock);
    bool pending = (log->n > 0 || log->committing) && seq >= log->seq;
    u64 target = log->seq + 1;
    if (pending && !log->committing && log->outstanding == 0) {
        /* blocks carried over from a failed install, and no operation to
           commit them: do it here */
        log->committing = true;
        spin_unlock_irqrestore(&log->lock, flags);
        commit(log);
        flags = spin_lock_irqsave(&log->lock);
        log->committing = false;
        spin_unlock_irqrestore(&log->lock, flags);
        wake_up(&log->wq);
        return;
    }
    if (pending)
        log->syncing++;
    spin_unlock_irqrestore(&log->lock, flags);
    if (!pending)
        return;
    current->wait_what = "log commit";
    wait_event(&log->wq, log->seq >= target || (!log->committing && log->n == 0));
    flags = spin_lock_irqsave(&log->lock);
    log->syncing--;
    spin_unlock_irqrestore(&log->lock, flags);
    wake_up(&log->wq);                      /* operations held for the commit */
}

void log_write(struct efs_log *log, struct buf *b)
{
    if (current->fs_op_depth <= 0)
        panic("log_write of block %u outside a transaction (missing fs_begin_op?)", b->blockno);
    if (b->error) {                         /* zeros from a failed read: never write them */
        fs_io_error(log->sb, "not logging block %u: it could not be read; the change is lost",
                    b->blockno);
        return;
    }
    unsigned long flags = spin_lock_irqsave(&log->lock);
    u32 i;
    for (i = 0; i < log->n; i++)
        if (log->blocks[i] == b->blockno)
            break;                          /* absorbed: already in this transaction */
    if (i == log->n) {
        if (log->n >= EFS_LOGSIZE) {        /* (the reservation is log->size; this is the array) */
            spin_unlock_irqrestore(&log->lock, flags);
            panic("transaction too big: %u blocks (an operation exceeded its %u?)",
                  log->n, log->opmax);
        }
        log->blocks[log->n++] = b->blockno;
        bool over = ++current->fs_op_blocks == log->opmax + 1 && !log->warned;
        if (over)
            log->warned = true;
        spin_unlock_irqrestore(&log->lock, flags);
        bpin(b);
        if (over)
            fs_error(log->sb, "an operation logged more than the %u blocks it reserved",
                     log->opmax);
        return;
    }
    log->absorbed++;
    spin_unlock_irqrestore(&log->lock, flags);
}

void log_print(struct efs_log *log, print_fn print)
{
    u64 tb = platform.timebase;
    print("  log: %lu commits (seq %lu), %lu blocks logged, %lu absorbed, largest %lu, "
          "avg commit %lu us; %d ops in progress, %u blocks pending; recovered %lu at mount%s%s\n",
          (unsigned long)log->commits, (unsigned long)log->seq, (unsigned long)log->logged,
          (unsigned long)log->absorbed, (unsigned long)log->max_n,
          (unsigned long)(log->commits ? log->commit_ticks * 1000000 / tb / log->commits : 0),
          log->outstanding, log->n, (unsigned long)log->recovered,
          log->crash_at ? "; fs.crash armed" : "",
          log->size < EFS_LOGSIZE ? "; small log (fs.logsize=)" : "");
}

void log_destroy(struct efs_log *log)
{
    log_sync(log);
    kfree(log);
}
