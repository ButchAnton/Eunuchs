/*
 * efs: the on-disk filesystem (format: efs_format.h). Implements struct
 * fs_ops for the VFS. All modifications go through the log; callers bracket
 * them with fs_begin_op/fs_end_op. Inode contents are protected by the
 * inode lock held by the VFS caller.
 *
 * Consistency problems noticed at run time (freeing a free block, pointers
 * outside the data area, ...) are reported with fs_error() and counted in
 * the superblock; `make test` also runs the host fsck on the image.
 */
#define LOG_SUBSYS SUBSYS_FS
#include <debug.h>
#include <fs.h>
#include <kstring.h>
#include <mm.h>
#include <printk.h>
#include <proc.h>
#include <uapi/errno.h>

struct efs_info {
    struct efs_super s;
    struct efs_log *log;
    spinlock_t alloc_lock;      /* bhint and the free counts; the bitmap and inode
                                   blocks themselves are guarded by their buffer locks */
    u32 bhint;                  /* where to start looking for free blocks */
    u32 nfree_blocks;           /* kept in memory so stats need no I/O */
    u32 nfree_inodes;
};

static struct efs_info *info(struct super_block *sb) { return sb->priv; }

/* ip changes in the open transaction: fsync(ip) waits for its commit. */
static void touched(struct inode *ip) { ip->dirty_seq = log_seq(info(ip->sb)->log); }
#define BREAD(...) bread(sb->disk, __VA_ARGS__)   /* every caller has its sb */

u64 rtc_time_ns(void);

/* ---- blocks ---- */

static void bzero_block(struct super_block *sb, u32 bno)
{
    struct buf *b = BREAD(bno);
    memset(b->data, 0, EFS_BSIZE);
    log_write(info(sb)->log, b);
    brelse(b);
}

static u32 balloc(struct super_block *sb)
{
    struct efs_info *fi = info(sb);
    u32 size = fi->s.size, per = EFS_BSIZE * 8;
    unsigned long flags = spin_lock_irqsave(&fi->alloc_lock);
    u32 hint = fi->bhint;
    spin_unlock_irqrestore(&fi->alloc_lock, flags);
    for (u32 n = 0; n < size; n++) {
        u32 bno = fi->s.datastart + (hint - fi->s.datastart + n) % (size - fi->s.datastart);
        if (n && bno == hint)
            break;
        struct buf *b = BREAD(fi->s.bmapstart + bno / per);
        if (b->error) {
            brelse(b);
            break;
        }
        u8 *byte = &b->data[(bno % per) / 8];
        u8 bit = 1 << (bno % 8);
        if (!(*byte & bit)) {
            *byte |= bit;
            log_write(fi->log, b);
            brelse(b);
            flags = spin_lock_irqsave(&fi->alloc_lock);
            fi->bhint = bno + 1 < size ? bno + 1 : fi->s.datastart;
            fi->nfree_blocks--;
            spin_unlock_irqrestore(&fi->alloc_lock, flags);
            bzero_block(sb, bno);
            return bno;
        }
        brelse(b);
    }
    pr_warn("efs: out of disk blocks\n");
    return 0;
}

static void bfree(struct super_block *sb, u32 bno)
{
    struct efs_info *fi = info(sb);
    if (bno < fi->s.datastart || bno >= fi->s.size) {
        fs_error(sb, "freeing block %u outside the data area [%u, %u)", bno, fi->s.datastart,
                 fi->s.size);
        return;
    }
    u32 per = EFS_BSIZE * 8;
    struct buf *b = BREAD(fi->s.bmapstart + bno / per);
    u8 *byte = &b->data[(bno % per) / 8];
    u8 bit = 1 << (bno % 8);
    if (b->error) {
        brelse(b);
        return;
    }
    if (!(*byte & bit)) {
        fs_error(sb, "freeing block %u which is already free (double free)", bno);
    } else {
        unsigned long flags = spin_lock_irqsave(&fi->alloc_lock);
        fi->nfree_blocks++;
        spin_unlock_irqrestore(&fi->alloc_lock, flags);
    }
    *byte &= ~bit;
    log_write(fi->log, b);
    brelse(b);
}

static bool block_ok(struct super_block *sb, u32 bno, struct inode *ip)
{
    if (bno >= info(sb)->s.datastart && bno < info(sb)->s.size)
        return true;
    fs_error(sb, "inode %u: block pointer %u outside the data area", ip->ino, bno);
    return false;
}

/* ---- inodes ---- */

static struct buf *inode_block(struct inode *ip, struct efs_dinode **d)
{
    struct super_block *sb = ip->sb;
    struct efs_info *fi = info(ip->sb);
    struct buf *b = BREAD(fi->s.inodestart + ip->ino / EFS_IPB);
    *d = (struct efs_dinode *)b->data + ip->ino % EFS_IPB;
    return b;
}

static int efs_read_inode(struct inode *ip)
{
    struct efs_dinode *d;
    if (ip->ino == 0 || ip->ino >= info(ip->sb)->s.ninodes) {
        fs_error(ip->sb, "inode number %u out of range", ip->ino);
        return -EIO;
    }
    struct buf *b = inode_block(ip, &d);
    if (b->error) {
        brelse(b);
        return -EIO;
    }
    ip->u.efs = *d;
    brelse(b);
    ip->type = d->type == EFS_T_DIR ? I_DIR : d->type == EFS_T_FILE ? I_FILE
             : d->type == EFS_T_SYMLINK ? I_LNK : I_FREE;
    ip->nlink = d->nlink;
    ip->mode = d->mode;
    ip->uid = d->uid;
    ip->gid = d->gid;
    ip->size = d->size;
    ip->mtime = d->mtime;
    ip->ctime = d->ctime;
    if (ip->type == I_FREE) {
        fs_error(ip->sb, "inode %u is free but referenced (a stale directory entry?)", ip->ino);
        return -EIO;
    }
    /* it may have changed in a transaction still open before it was dropped
       from the cache: fsync waits for the newest such transaction */
    ip->dirty_seq = __atomic_load_n(&ip->sb->evicted_seq, __ATOMIC_RELAXED);
    return 0;
}

/*
 * ip->u.efs is the inode as on disk: a change of mode, owner or link count
 * (chmod, chown, link, unlink, rename's replaced target) is a status change,
 * so it sets ctime. Writes and truncation set it with mtime.
 */
static int efs_write_inode(struct inode *ip)
{
    struct efs_dinode *d;
    touched(ip);
    if (ip->type != I_FREE && (ip->mode != ip->u.efs.mode || ip->uid != ip->u.efs.uid ||
                               ip->gid != ip->u.efs.gid || ip->nlink != ip->u.efs.nlink))
        ip->ctime = rtc_time_ns();
    struct buf *b = inode_block(ip, &d);
    ip->u.efs.type = ip->type == I_DIR ? EFS_T_DIR : ip->type == I_FILE ? EFS_T_FILE
                   : ip->type == I_LNK ? EFS_T_SYMLINK : EFS_T_FREE;
    ip->u.efs.nlink = ip->nlink;
    ip->u.efs.mode = ip->mode;
    ip->u.efs.uid = ip->uid;
    ip->u.efs.gid = ip->gid;
    ip->u.efs.size = ip->size;
    ip->u.efs.mtime = ip->mtime;
    ip->u.efs.ctime = ip->ctime;
    *d = ip->u.efs;
    log_write(info(ip->sb)->log, b);
    brelse(b);
    return 0;
}

static struct inode *efs_alloc_inode(struct super_block *sb, enum itype type)
{
    struct efs_info *fi = info(sb);
    for (u32 ino = 1; ino < fi->s.ninodes; ino++) {
        struct buf *b = BREAD(fi->s.inodestart + ino / EFS_IPB);
        struct efs_dinode *d = (struct efs_dinode *)b->data + ino % EFS_IPB;
        if (d->type == EFS_T_FREE && !b->error) {
            memset(d, 0, sizeof(*d));
            d->type = type == I_DIR ? EFS_T_DIR : type == I_LNK ? EFS_T_SYMLINK : EFS_T_FILE;
            d->mtime = d->ctime = rtc_time_ns();
            log_write(fi->log, b);
            brelse(b);
            unsigned long flags = spin_lock_irqsave(&fi->alloc_lock);
            fi->nfree_inodes--;
            spin_unlock_irqrestore(&fi->alloc_lock, flags);
            struct inode *ip = iget(sb, ino);
            if (!ip) {
                /* out of memory: give the inode back rather than leave it
                   allocated with no directory entry (the block is pinned
                   in this transaction, so it is still cached) */
                b = BREAD(fi->s.inodestart + ino / EFS_IPB);
                ((struct efs_dinode *)b->data + ino % EFS_IPB)->type = EFS_T_FREE;
                log_write(fi->log, b);
                brelse(b);
                flags = spin_lock_irqsave(&fi->alloc_lock);
                fi->nfree_inodes++;
                spin_unlock_irqrestore(&fi->alloc_lock, flags);
            }
            return ip;
        }
        brelse(b);
    }
    pr_warn("efs: out of inodes\n");
    return NULL;
}

/* Entry `idx` of indirect block `ind`, allocating a block for it if asked. */
static u32 ind_get(struct inode *ip, u32 ind, u64 idx, bool alloc)
{
    struct super_block *sb = ip->sb;
    if (!block_ok(ip->sb, ind, ip))
        return 0;
    struct buf *b = BREAD(ind);
    u32 *a = (u32 *)b->data;
    u32 bno = a[idx];
    if (!bno && alloc && (bno = balloc(ip->sb))) {
        a[idx] = bno;
        log_write(info(ip->sb)->log, b);
    }
    brelse(b);
    return bno;
}

/* Make sure *slot (an inode address field) holds a block; 0 on failure. */
static u32 ensure(struct inode *ip, u32 *slot, bool alloc)
{
    if (!*slot && alloc)
        *slot = balloc(ip->sb);
    return *slot;
}

/* Disk block for file block `bn`; 0 if unallocated and !alloc (or no space). */
static u32 bmap(struct inode *ip, u64 bn, bool alloc)
{
    u32 *addrs = ip->u.efs.addrs;

    if (bn < EFS_NDIRECT)
        return ensure(ip, &addrs[bn], alloc);
    bn -= EFS_NDIRECT;
    if (bn < EFS_NINDIRECT) {
        u32 ind = ensure(ip, &addrs[EFS_NDIRECT], alloc);
        return ind ? ind_get(ip, ind, bn, alloc) : 0;
    }
    bn -= EFS_NINDIRECT;
    if (bn >= (u64)EFS_NINDIRECT * EFS_NINDIRECT)
        return 0;
    u32 dbl = ensure(ip, &addrs[EFS_NDIRECT + 1], alloc);
    u32 ind = dbl ? ind_get(ip, dbl, bn / EFS_NINDIRECT, alloc) : 0;
    return ind ? ind_get(ip, ind, bn % EFS_NINDIRECT, alloc) : 0;
}

/* Free the blocks listed in an indirect block from index `from` on, and
   the block itself if that is all of them. A block freed whole is not
   cleared or logged (balloc zeroes blocks when it hands them out again),
   so freeing a large file logs only the bitmap blocks, the inode's block
   and at most two partly freed indirect blocks. */
static void free_ind(struct super_block *sb, u32 bno, u64 from, int depth, struct inode *ip)
{
    if (!block_ok(sb, bno, ip))
        return;
    struct buf *b = BREAD(bno);
    if (b->error) {                     /* can't see what it points to: leak, don't guess */
        fs_error(sb, "inode %u: indirect block %u unreadable; its blocks stay allocated",
                 ip->ino, bno);
        brelse(b);
        return;
    }
    u32 *a = (u32 *)b->data;
    u64 per = depth == 2 ? EFS_NINDIRECT : 1;
    bool whole = from == 0, changed = false;
    for (u64 i = 0; i < EFS_NINDIRECT; i++) {
        if (!a[i])
            continue;
        if (depth == 2) {
            u64 first = i * per;
            if (first + per <= from)
                continue;
            u64 sub = from > first ? from - first : 0;
            free_ind(sb, a[i], sub, 1, ip);
            if (sub == 0 && !whole) {
                a[i] = 0;
                changed = true;
            }
        } else if (i >= from) {
            bfree(sb, a[i]);
            if (!whole) {
                a[i] = 0;
                changed = true;
            }
        }
    }
    if (changed)
        log_write(info(sb)->log, b);
    brelse(b);
    if (whole)
        bfree(sb, bno);
}

static int efs_truncate(struct inode *ip, u64 size)
{
    struct super_block *sb = ip->sb;
    touched(ip);
    u32 *addrs = ip->u.efs.addrs;
    /* the block where the data now ends: zero it past the end, so that
       growing the file again shows zeros, not what was cut off */
    u64 edge = size < ip->size ? size : ip->size;
    if (edge % EFS_BSIZE) {
        u32 bno = bmap(ip, edge / EFS_BSIZE, false);
        if (bno) {
            struct buf *b = BREAD(bno);
            memset(b->data + edge % EFS_BSIZE, 0, EFS_BSIZE - edge % EFS_BSIZE);
            log_write(info(sb)->log, b);
            brelse(b);
        }
    }
    u64 keep = (size + EFS_BSIZE - 1) / EFS_BSIZE;      /* blocks to keep */

    for (u64 i = keep; i < EFS_NDIRECT; i++) {
        if (addrs[i]) {
            bfree(sb, addrs[i]);
            addrs[i] = 0;
        }
    }
    u64 from = keep > EFS_NDIRECT ? keep - EFS_NDIRECT : 0;
    if (addrs[EFS_NDIRECT] && from < EFS_NINDIRECT) {
        free_ind(sb, addrs[EFS_NDIRECT], from, 1, ip);
        if (from == 0)
            addrs[EFS_NDIRECT] = 0;
    }
    from = keep > EFS_NDIRECT + EFS_NINDIRECT ? keep - EFS_NDIRECT - EFS_NINDIRECT : 0;
    if (addrs[EFS_NDIRECT + 1]) {
        free_ind(sb, addrs[EFS_NDIRECT + 1], from, 2, ip);
        if (from == 0)
            addrs[EFS_NDIRECT + 1] = 0;
    }
    ip->size = size;
    ip->mtime = ip->ctime = rtc_time_ns();
    return efs_write_inode(ip);
}

static void efs_free_inode(struct inode *ip)
{
    efs_truncate(ip, 0);
    ip->type = I_FREE;
    ip->nlink = 0;
    efs_write_inode(ip);
    struct efs_info *fi = info(ip->sb);
    unsigned long flags = spin_lock_irqsave(&fi->alloc_lock);
    fi->nfree_inodes++;
    spin_unlock_irqrestore(&fi->alloc_lock, flags);
}

static long efs_read(struct inode *ip, void *dst, u64 off, size_t n, bool user)
{
    struct super_block *sb = ip->sb;
    if (off >= ip->size)
        return 0;
    if (n > ip->size - off)
        n = ip->size - off;
    size_t done = 0;
    while (done < n) {
        u64 bn = (off + done) / EFS_BSIZE;
        size_t boff = (off + done) % EFS_BSIZE;
        size_t chunk = MIN(n - done, (size_t)EFS_BSIZE - boff);
        u32 bno = bmap(ip, bn, false);
        const void *src;
        struct buf *b = NULL;
        static const u8 zeros[EFS_BSIZE];
        if (bno) {
            b = BREAD(bno);
            if (b->error) {
                brelse(b);
                return done ? (long)done : -EIO;
            }
            src = b->data + boff;
        } else {
            src = zeros;                        /* hole */
        }
        long r = user ? copy_to_user((uintptr_t)dst + done, src, chunk)
                      : (memcpy((u8 *)dst + done, src, chunk), 0);
        if (b)
            brelse(b);
        if (r)
            return done ? (long)done : -EFAULT;
        done += chunk;
    }
    return done;
}

static long efs_write(struct inode *ip, const void *src, u64 off, size_t n, bool user)
{
    struct super_block *sb = ip->sb;
    touched(ip);
    bool eio = false;
    if (off + n > EFS_MAXFILE)
        return -EFBIG;
    size_t done = 0;
    while (done < n) {
        u64 bn = (off + done) / EFS_BSIZE;
        size_t boff = (off + done) % EFS_BSIZE;
        size_t chunk = MIN(n - done, (size_t)EFS_BSIZE - boff);
        u32 bno = bmap(ip, bn, true);
        if (!bno)
            break;                              /* disk full */
        struct buf *b = BREAD(bno);
        if (b->error) {
            brelse(b);
            eio = true;
            break;
        }
        long r = user ? copy_from_user(b->data + boff, (uintptr_t)src + done, chunk)
                      : (memcpy(b->data + boff, (const u8 *)src + done, chunk), 0);
        if (r) {
            brelse(b);
            break;
        }
        log_write(info(ip->sb)->log, b);
        brelse(b);
        done += chunk;
    }
    if (off + done > ip->size)
        ip->size = off + done;
    ip->mtime = ip->ctime = rtc_time_ns();
    efs_write_inode(ip);
    if (!done && n)
        return eio ? -EIO : user ? -EFAULT : -ENOSPC;
    return done;
}

/* ---- directories ---- */

static bool name_ok(const char *name)
{
    size_t n = strlen(name);
    return n > 0 && n <= EFS_NAMELEN && !strchr(name, '/');
}

/* Find `name`; returns its inode number and the entry offset. */
static u32 dir_find(struct inode *dir, const char *name, u64 *offp)
{
    struct efs_dirent de;
    for (u64 off = 0; off < dir->size; off += sizeof(de)) {
        if (efs_read(dir, &de, off, sizeof(de), false) != sizeof(de)) {
            fs_error(dir->sb, "directory inode %u: short read at %lu", dir->ino,
                     (unsigned long)off);
            return 0;
        }
        if (de.ino && !strncmp(de.name, name, sizeof(de.name))) {
            if (offp)
                *offp = off;
            return de.ino;
        }
    }
    return 0;
}

static u32 efs_lookup(struct inode *dir, const char *name)
{
    return dir_find(dir, name, NULL);
}

static int efs_link(struct inode *dir, const char *name, u32 ino)
{
    struct efs_dirent de;
    u64 off;
    if (!name_ok(name))
        return strlen(name) > EFS_NAMELEN ? -ENAMETOOLONG : -EINVAL;
    if (dir_find(dir, name, NULL))
        return -EEXIST;
    for (off = 0; off < dir->size; off += sizeof(de)) {
        efs_read(dir, &de, off, sizeof(de), false);
        if (!de.ino)
            break;                              /* reuse a free slot */
    }
    memset(&de, 0, sizeof(de));
    de.ino = ino;
    strlcpy(de.name, name, sizeof(de.name));
    return efs_write(dir, &de, off, sizeof(de), false) == sizeof(de) ? 0 : -ENOSPC;
}

static int efs_unlink(struct inode *dir, const char *name)
{
    u64 off;
    if (!dir_find(dir, name, &off))
        return -ENOENT;
    struct efs_dirent de;
    memset(&de, 0, sizeof(de));
    return efs_write(dir, &de, off, sizeof(de), false) == sizeof(de) ? 0 : -EIO;
}

static int efs_readdir(struct inode *dir, u64 *off, struct kdirent *out)
{
    struct efs_dirent de;
    while (*off < dir->size) {
        if (efs_read(dir, &de, *off, sizeof(de), false) != sizeof(de))
            return 0;
        *off += sizeof(de);
        if (de.ino) {
            out->ino = de.ino;
            out->type = DT_UNKNOWN;
            strlcpy(out->name, de.name, sizeof(out->name));
            return 1;
        }
    }
    return 0;
}

static void efs_begin_op(struct super_block *sb) { log_begin(info(sb)->log); }
static void efs_end_op(struct super_block *sb) { log_end(info(sb)->log); }
static void efs_sync(struct super_block *sb) { log_sync(info(sb)->log); }
static int efs_fsync(struct inode *ip)
{
    log_sync_seq(info(ip->sb)->log, __atomic_load_n(&ip->dirty_seq, __ATOMIC_RELAXED));
    return 0;
}

/* Free blocks counted from the on-disk bitmap (tests compare with the counter). */
u32 efs_free_blocks(struct super_block *sb)
{
    struct efs_info *fi = info(sb);
    u32 used = 0, per = EFS_BSIZE * 8;
    struct buf *b = NULL;
    for (u32 bno = fi->s.datastart; bno < fi->s.size; bno++) {
        if (!b || bno % per == 0 || bno == fi->s.datastart) {
            if (b)
                brelse(b);
            b = BREAD(fi->s.bmapstart + bno / per);
        }
        used += (b->data[(bno % per) / 8] >> (bno % 8)) & 1;
    }
    if (b)
        brelse(b);
    return fi->s.size - fi->s.datastart - used;
}

u32 efs_free_blocks_counter(struct super_block *sb)
{
    return info(sb)->nfree_blocks;
}

/* No I/O and no sleeping locks: safe from the debug monitor. */
static void efs_stat_fs(struct super_block *sb, print_fn print)
{
    struct efs_info *fi = info(sb);
    u32 data = fi->s.size - fi->s.datastart;
    print("  efs: %u blocks of %d bytes; data %u used, %u free; inodes %u used, %u free\n",
          fi->s.size, EFS_BSIZE, data - fi->nfree_blocks, fi->nfree_blocks,
          fi->s.ninodes - 1 - fi->nfree_inodes, fi->nfree_inodes);
    log_print(fi->log, print);
}

static void efs_statfs(struct super_block *sb, struct statfs *st)
{
    struct efs_info *fi = info(sb);
    st->f_blocks = fi->s.size - fi->s.datastart;
    st->f_bfree = st->f_bavail = fi->nfree_blocks;
    st->f_files = fi->s.ninodes - 1;
    st->f_ffree = fi->nfree_inodes;
}

static void efs_unmount(struct super_block *sb)
{
    struct efs_info *fi = info(sb);
    log_destroy(fi->log);
    kfree(fi);
    sb->priv = NULL;
}

static const struct fs_ops efs_ops = {
    .statfs = efs_statfs,
    .unmount = efs_unmount,
    .read_inode = efs_read_inode,
    .write_inode = efs_write_inode,
    .alloc_inode = efs_alloc_inode,
    .free_inode = efs_free_inode,
    .read = efs_read,
    .write = efs_write,
    .truncate = efs_truncate,
    .lookup = efs_lookup,
    .link = efs_link,
    .unlink = efs_unlink,
    .readdir = efs_readdir,
    .begin_op = efs_begin_op,
    .end_op = efs_end_op,
    .stat_fs = efs_stat_fs,
    .sync = efs_sync,
    .fsync = efs_fsync,
};

static int efs_mount(struct super_block *sb)
{
    struct efs_info *fi = kzalloc(sizeof(*fi));
    struct buf *b = BREAD(1);
    memcpy(&fi->s, b->data, sizeof(fi->s));
    brelse(b);
    if (fi->s.magic != EFS_MAGIC) {
        pr_err("efs: not an efs filesystem (magic %#x, want %#x)\n", fi->s.magic, EFS_MAGIC);
        kfree(fi);
        return -EINVAL;
    }
    if (fi->s.bsize != EFS_BSIZE || fi->s.version != EFS_VERSION) {
        pr_err("efs: unsupported block size %u / version %u\n", fi->s.bsize, fi->s.version);
        kfree(fi);
        return -EINVAL;
    }
    spin_init(&fi->alloc_lock, "efs-alloc");
    fi->bhint = fi->s.datastart;
    sb->priv = fi;
    fi->log = log_create(sb, &fi->s);          /* replays a committed log */
    sb->root = iget(sb, EFS_ROOT_INO);
    fi->nfree_blocks = efs_free_blocks(sb);
    for (u32 blk = 0; blk < (fi->s.ninodes + EFS_IPB - 1) / EFS_IPB; blk++) {
        struct buf *b = BREAD(fi->s.inodestart + blk);
        for (u32 i = 0; i < EFS_IPB; i++) {
            u32 ino = blk * EFS_IPB + i;
            if (ino >= 1 && ino < fi->s.ninodes)
                fi->nfree_inodes += ((struct efs_dinode *)b->data)[i].type == EFS_T_FREE;
        }
        brelse(b);
    }
    pr_info("efs: %u blocks, %u inodes, log %u blocks at %u\n", fi->s.size, fi->s.ninodes,
            fi->s.nlog, fi->s.logstart);
    return 0;
}

/* The volume label of the efs filesystem on a disk (before mounting it). */
int efs_label(int disk, char out[17])
{
    struct buf *b = bread(disk, 1);
    const struct efs_super *s = (const void *)b->data;
    int r = -1;
    if (s->magic == EFS_MAGIC) {
        memcpy(out, s->label, 16);
        out[16] = 0;
        r = 0;
    }
    brelse(b);
    return r;
}

const struct fs_type efs_type = { .name = "efs", .mount = efs_mount, .ops = &efs_ops };
