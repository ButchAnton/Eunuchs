#include <fault.h>
#include <fs.h>
#include <kstring.h>
#include <ktest.h>
#include <mm.h>
#include <sched.h>
#include <uapi/errno.h>

/* Kernel-side file helpers (kernel buffers: user = false). */
static int kwrite(const char *path, const void *data, size_t n, u64 off)
{
    int err;
    struct file *f = vfs_open(path, O_RDWR | O_CREAT, 0644, &err);
    if (!f)
        return err;
    f->off = off;
    long r = file_write(f, data, n, false);
    file_close(f);
    return r == (long)n ? 0 : -EIO;
}

static long kread(const char *path, void *buf, size_t n, u64 off)
{
    int err;
    struct file *f = vfs_open(path, O_RDONLY, 0, &err);
    if (!f)
        return err;
    f->off = off;
    long r = file_read(f, buf, n, false);
    file_close(f);
    return r;
}

KTEST(fs_ops_release_buffers_and_inodes)
{
    int inodes = icache_busy();
    KT_EXPECT_EQ(bcache_busy(), 0);

    KT_ASSERT(vfs_mkdir("/tmp/kt", 0755) == 0);
    KT_EXPECT_EQ(kwrite("/tmp/kt/a", "hello", 5, 0), 0);
    char buf[16] = { 0 };
    KT_EXPECT_EQ(kread("/tmp/kt/a", buf, sizeof(buf), 0), 5);
    KT_EXPECT_STREQ(buf, "hello");
    KT_EXPECT_EQ(vfs_rename("/tmp/kt/a", "/tmp/kt/b"), 0);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt", true), -ENOTEMPTY);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt/b", false), 0);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt", true), 0);

    /* Every buffer released, every inode reference dropped. */
    KT_EXPECT_EQ(bcache_busy(), 0);
    KT_EXPECT_EQ(icache_busy(), inodes);
}

KTEST(fs_sparse_file_and_truncate)
{
    struct super_block *sb = root_inode->sb;
    u32 free0 = efs_free_blocks(sb);

    /* One byte at 5 MiB: data + indirect + double-indirect blocks only. */
    KT_ASSERT(kwrite("/tmp/kt_sparse", "Z", 1, 5UL << 20) == 0);
    u32 used = free0 - efs_free_blocks(sb);
    KT_EXPECT(used >= 3 && used <= 4);

    char buf[8];
    memset(buf, 0x55, sizeof(buf));
    KT_EXPECT_EQ(kread("/tmp/kt_sparse", buf, sizeof(buf), 12345), 8);
    KT_EXPECT(memchr_inv(buf, 0, sizeof(buf)) == NULL);            /* holes read as zeros */
    KT_EXPECT_EQ(kread("/tmp/kt_sparse", buf, 4, 5UL << 20), 1);
    KT_EXPECT_EQ(buf[0], 'Z');

    int err;
    struct file *f = vfs_open("/tmp/kt_sparse", O_WRONLY | O_TRUNC, 0, &err);
    KT_ASSERT(f != NULL);
    file_close(f);
    KT_EXPECT_EQ(efs_free_blocks(sb), free0);                       /* all blocks back */
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt_sparse", false), 0);
}

KTEST(fs_path_walk)
{
    int err = 0;
    struct inode *ip = namei("/", &err);
    KT_EXPECT(ip == root_inode);
    iput(ip);
    ip = namei("/dev/..", &err);                    /* out of a mounted fs */
    KT_EXPECT(ip == root_inode);
    iput(ip);
    ip = namei("/dev/null", &err);
    KT_ASSERT(ip != NULL);
    ilock(ip);
    KT_EXPECT_EQ(ip->type, I_CHR);
    iunlockput(ip);

    char name[EFS_NAMELEN + 1];
    ip = nameiparent("/tmp/newfile", name, &err);
    KT_ASSERT(ip != NULL);
    KT_EXPECT_STREQ(name, "newfile");
    iput(ip);
    KT_EXPECT(namei("/no/such/path", &err) == NULL && err == -ENOENT);
    KT_EXPECT(namei("/etc/motd/x", &err) == NULL && err == -ENOTDIR);
    KT_EXPECT(nameiparent("/", name, &err) == NULL);
}

KTEST(fs_no_errors_recorded)
{
    KT_EXPECT_EQ(root_inode->sb->errors, 0);
    /* The in-memory free count must match the on-disk bitmap. */
    KT_EXPECT_EQ(efs_free_blocks_counter(root_inode->sb), efs_free_blocks(root_inode->sb));
}

/*
 * A write error turns the filesystem read-only (fs.errors=remount-ro):
 * changes fail with EROFS, reads still work, fsync reports the lost writes
 * once per open file, and remount,rw allows changes again. The rewrite
 * under injected disk errors stores what the file already holds, so the
 * writes that never reach the disk lose nothing.
 */
KTEST(fs_write_errors_make_the_filesystem_read_only_and_fsync_reports_them)
{
    struct super_block *sb = root_inode->sb;
    u64 errors0 = sb->errors, wb0 = sb->wb_errors;
    KT_ASSERT(kwrite("/tmp/kt_ro", "same", 4, 0) == 0);
    int err;
    struct file *f = vfs_open("/tmp/kt_ro", O_RDWR, 0, &err);
    KT_ASSERT(f != NULL);

    u32 old = fault_set_testing(FAULT_BLK, 100, current);
    file_write(f, "same", 4, false);            /* its commit cannot reach the disk */
    fault_set_testing(FAULT_BLK, old, NULL);
    KT_EXPECT(sb->flags & SB_RDONLY);
    KT_EXPECT(sb->flags & SB_ERRORS_RO);
    KT_EXPECT(sb->wb_errors > wb0);

    KT_EXPECT_EQ(vfs_mkdir("/tmp/kt_rodir", 0755), -EROFS);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt_ro", false), -EROFS);
    KT_EXPECT_EQ(file_write(f, "x", 1, false), -EROFS);
    KT_EXPECT(vfs_open("/tmp/kt_ro", O_WRONLY, 0, &err) == NULL && err == -EROFS);
    KT_EXPECT(vfs_open("/tmp/kt_new", O_WRONLY | O_CREAT, 0644, &err) == NULL && err == -EROFS);
    char buf[8] = { 0 };
    KT_EXPECT_EQ(kread("/tmp/kt_ro", buf, sizeof(buf), 0), 4);
    KT_EXPECT_STREQ(buf, "same");

    struct file *later = vfs_open("/tmp/kt_ro", O_RDONLY, 0, &err);
    KT_ASSERT(later != NULL);
    KT_EXPECT_EQ(vfs_fsync(f), -EIO);           /* once, to the file open at the time */
    KT_EXPECT_EQ(vfs_fsync(f), 0);
    KT_EXPECT_EQ(vfs_fsync(later), 0);          /* opened after: nothing lost for it */
    file_close(later);

    KT_EXPECT_EQ(vfs_remount("/", false), 0);
    KT_EXPECT_EQ(sb->flags & (SB_RDONLY | SB_ERRORS_RO), 0);
    f->off = 0;
    KT_EXPECT_EQ(file_write(f, "same", 4, false), 4);   /* on disk for real now */
    KT_EXPECT_EQ(vfs_fsync(f), 0);
    file_close(f);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt_ro", false), 0);

    /* a clean read-only remount refuses changes the same way */
    KT_EXPECT_EQ(vfs_remount("/", true), 0);
    KT_EXPECT_EQ(vfs_mkdir("/tmp/kt_rodir", 0755), -EROFS);
    KT_EXPECT_EQ(vfs_remount("/", false), 0);
    sb->errors = errors0;                       /* expected ones (fs_no_errors_recorded) */
}

static volatile int holding, release_hold, fsynced;

static void hold_transaction(void *arg)
{
    struct super_block *sb = arg;
    fs_begin_op(sb);                            /* keeps the transaction from committing */
    __atomic_store_n(&holding, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&release_hold, __ATOMIC_ACQUIRE))
        sleep_ms(2);
    fs_end_op(sb);
}

static void fsync_file(void *arg)
{
    vfs_fsync(arg);
    __atomic_store_n(&fsynced, 1, __ATOMIC_RELEASE);
}

static bool wait_set(volatile int *flag, int ms)
{
    for (int i = 0; i < ms / 2 && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); i++)
        sleep_ms(2);
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

/*
 * fsync waits for the transaction that last changed the file and no other:
 * with a transaction held open, a file changed in it waits for the commit,
 * while a file whose changes were committed earlier returns at once.
 */
KTEST(fs_fsync_waits_only_for_the_files_own_transaction)
{
    struct super_block *sb = root_inode->sb;
    KT_ASSERT(kwrite("/tmp/kt_fa", "a", 1, 0) == 0);
    KT_ASSERT(kwrite("/tmp/kt_fb", "b", 1, 0) == 0);
    int err;
    struct file *fa = vfs_open("/tmp/kt_fa", O_RDWR, 0, &err);
    struct file *fb = vfs_open("/tmp/kt_fb", O_RDWR, 0, &err);
    KT_ASSERT(fa != NULL && fb != NULL);

    holding = release_hold = fsynced = 0;
    struct thread *h = kthread_create("kt-hold", hold_transaction, sb);
    KT_ASSERT(h != NULL);
    KT_EXPECT(wait_set(&holding, 1000));
    KT_EXPECT_EQ(file_write(fb, "B", 1, false), 1);     /* joins the held transaction */
    KT_EXPECT(fb->ip->dirty_seq > fa->ip->dirty_seq);
    KT_EXPECT_EQ(vfs_fsync(fa), 0);             /* committed already: no wait */

    struct thread *s = kthread_create("kt-fsync", fsync_file, fb);
    KT_ASSERT(s != NULL);
    sleep_ms(50);
    KT_EXPECT_EQ(fsynced, 0);                   /* waits for the held transaction */
    __atomic_store_n(&release_hold, 1, __ATOMIC_RELEASE);
    KT_EXPECT(wait_set(&fsynced, 2000));
    kthread_join(h);
    kthread_join(s);

    file_close(fa);
    file_close(fb);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt_fa", false), 0);
    KT_EXPECT_EQ(vfs_unlink("/tmp/kt_fb", false), 0);
}
