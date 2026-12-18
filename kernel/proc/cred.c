/* Credentials, file modes and ownership, time. */
#include <fs.h>
#include <kstring.h>
#include <platform.h>
#include <proc.h>
#include <riscv.h>
#include <uapi/errno.h>

u64 rtc_time_ns(void);

long do_getuid(const u64 *a) { (void)a; return current_proc()->uid; }
long do_geteuid(const u64 *a) { (void)a; return current_proc()->euid; }
long do_getgid(const u64 *a) { (void)a; return current_proc()->gid; }
long do_getegid(const u64 *a) { (void)a; return current_proc()->egid; }

long do_setuid(const u64 *a)
{
    struct proc *p = current_proc();
    u16 uid = (u16)a[0];
    if (p->euid == 0)
        p->uid = p->euid = p->suid = uid;
    else if (uid == p->uid || uid == p->suid)
        p->euid = uid;
    else
        return -EPERM;
    return 0;
}

long do_setgid(const u64 *a)
{
    struct proc *p = current_proc();
    u16 gid = (u16)a[0];
    if (p->euid == 0)
        p->gid = p->egid = p->sgid = gid;
    else if (gid == p->gid || gid == p->sgid)
        p->egid = gid;
    else
        return -EPERM;
    return 0;
}

bool proc_in_group(const struct proc *p, unsigned gid)
{
    if (!p || gid == p->egid)
        return true;
    for (int i = 0; i < p->ngroups; i++)
        if (p->groups[i] == gid)
            return true;
    return false;
}

/* getgroups(size, list): the supplementary groups; size 0 asks how many. */
long do_getgroups(const u64 *a)
{
    struct proc *p = current_proc();
    long size = (long)a[0];
    if (size == 0)
        return p->ngroups;
    if (size < p->ngroups)
        return -EINVAL;
    if (p->ngroups && copy_to_user(a[1], p->groups, p->ngroups * sizeof(u16)))  /* (gid_t: 16 bits) */
        return -EFAULT;
    return p->ngroups;
}

/* setgroups(size, list): root only. */
long do_setgroups(const u64 *a)
{
    struct proc *p = current_proc();
    long size = (long)a[0];
    if (p->euid != 0)
        return -EPERM;
    if (size < 0 || size > NGROUPS_MAX)
        return -EINVAL;
    u16 g[NGROUPS_MAX];
    if (size && copy_from_user(g, a[1], size * sizeof(u16)))
        return -EFAULT;
    memcpy(p->groups, g, sizeof(g));
    p->ngroups = (u8)size;
    return 0;
}

long do_umask(const u64 *a)
{
    struct proc *p = current_proc();
    u16 old = p->umask;
    p->umask = a[0] & 0777;
    return old;
}

static long get_inode(uintptr_t upath, struct inode **ipp)
{
    char path[PATH_MAX];
    long r = strncpy_from_user(path, upath, sizeof(path));
    if (r < 0)
        return r;
    int err;
    *ipp = namei(path, &err);
    return *ipp ? 0 : err;
}

/*
 * Inode changes take the transaction before the inode lock, as writes do:
 * the other order can deadlock waiting for log space.
 */
static long chmod_inode(struct inode *ip, u64 mode)
{
    struct proc *p = current_proc();
    if (!ip->sb->ops->write_inode) {
        iput(ip);
        return -EPERM;
    }
    if (fs_writable(ip->sb)) {
        iput(ip);
        return -EROFS;
    }
    fs_begin_op(ip->sb);
    ilock(ip);
    long r = 0;
    if (p->euid != 0 && p->euid != ip->uid) {
        r = -EPERM;
    } else {
        ip->mode = mode & 07777;
        r = ip->sb->ops->write_inode(ip);     /* devfs refuses most nodes */
    }
    iunlock(ip);
    fs_end_op(ip->sb);
    iput(ip);
    return r;
}

long do_fchmodat(const u64 *a)
{
    struct inode *ip;
    if ((long)a[0] != AT_FDCWD)
        return -EINVAL;
    long r = get_inode(a[1], &ip);
    return r ? r : chmod_inode(ip, a[2]);
}

long do_fchmod(const u64 *a)
{
    struct proc *p = current_proc();
    if (a[0] >= NOFILE || !p->files[a[0]] || !p->files[a[0]]->ip)
        return -EBADF;
    return chmod_inode(idup(p->files[a[0]]->ip), a[1]);
}

u64 rtc_time_ns(void);

/*
 * utimensat(dirfd, path, times, flags): set a file's modification time
 * (efs keeps no access time, so times[0] is accepted and ignored). A NULL
 * path means the open file dirfd (futimens). NULL times means now.
 */
long do_utimensat(const u64 *a)
{
    struct proc *p = current_proc();
    struct inode *ip;
    if (!a[1]) {
        if (a[0] >= NOFILE || !p->files[a[0]] || !p->files[a[0]]->ip)
            return -EBADF;
        ip = idup(p->files[a[0]]->ip);
    } else {
        if ((long)a[0] != AT_FDCWD)
            return -EINVAL;
        long r = get_inode(a[1], &ip);
        if (r)
            return r;
    }
    u64 now = rtc_time_ns(), mtime = now;
    int omit = 0, explicit_time = 0;
    if (a[2]) {
        struct timespec ts[2];
        if (copy_from_user(ts, a[2], sizeof(ts))) {
            iput(ip);
            return -EFAULT;
        }
        if (ts[1].tv_nsec == UTIME_OMIT) {
            omit = 1;
        } else if (ts[1].tv_nsec != UTIME_NOW) {
            if (ts[1].tv_nsec < 0 || ts[1].tv_nsec >= 1000000000 || ts[1].tv_sec < 0) {
                iput(ip);
                return -EINVAL;
            }
            mtime = (u64)ts[1].tv_sec * 1000000000ULL + (u64)ts[1].tv_nsec;
            explicit_time = 1;
        }
    }
    if (!ip->sb->ops->write_inode) {
        iput(ip);
        return -EPERM;
    }
    if (fs_writable(ip->sb)) {
        iput(ip);
        return -EROFS;
    }
    fs_begin_op(ip->sb);
    ilock(ip);
    long r = 0;
    /* setting a chosen time needs ownership; "now" also needs write permission */
    if (p->euid != 0 && p->euid != ip->uid &&
        (explicit_time || !(ip->mode & (p->egid == ip->gid ? 0020 : 0002)))) {
        r = explicit_time ? -EPERM : -EACCES;
    } else if (!omit) {
        ip->mtime = mtime;
        ip->ctime = now;
        ip->sb->ops->write_inode(ip);
    }
    iunlock(ip);
    fs_end_op(ip->sb);
    iput(ip);
    return r;
}

/*
 * chown: root may give a file to anyone. The owner may change only the group,
 * to their effective group (there are no supplementary groups); uid -1, or
 * the owner's own uid, leaves the owner as it is. A change by anyone but
 * root clears the set-user-ID and set-group-ID bits.
 */
long do_fchownat(const u64 *a)
{
    struct inode *ip;
    if ((long)a[0] != AT_FDCWD)
        return -EINVAL;
    struct proc *p = current_proc();
    long uid = (long)a[2], gid = (long)a[3];
    long r = get_inode(a[1], &ip);
    if (r)
        return r;
    if (!ip->sb->ops->write_inode) {
        iput(ip);
        return -EPERM;
    }
    if (fs_writable(ip->sb)) {
        iput(ip);
        return -EROFS;
    }
    fs_begin_op(ip->sb);
    ilock(ip);
    if (p->euid != 0 && (p->euid != ip->uid || (uid != -1 && (u16)uid != ip->uid) ||
                         (gid != -1 && !proc_in_group(p, (u16)gid) && (u16)gid != ip->gid))) {
        r = -EPERM;                     /* only root gives files away */
    } else {
        if (uid != -1)
            ip->uid = (u16)uid;
        if (gid != -1)
            ip->gid = (u16)gid;
        if (p->euid != 0 && ip->type == I_FILE)
            ip->mode &= ~(S_ISUID | S_ISGID);
        r = ip->sb->ops->write_inode(ip);
    }
    iunlock(ip);
    fs_end_op(ip->sb);
    iput(ip);
    return r;
}

/*
 * faccessat(dirfd, path, mode): as POSIX access(), with the real user and
 * group ids, so a set-user-ID program can ask what its user may do. (This
 * call has no flags argument, so no AT_EACCESS: that is faccessat2.)
 */
long do_faccessat(const u64 *a)
{
    struct inode *ip;
    if ((long)a[0] != AT_FDCWD)
        return -EINVAL;
    if (a[2] & ~7UL)
        return -EINVAL;                 /* not a combination of R_OK, W_OK, X_OK */
    long r = get_inode(a[1], &ip);
    if (r)
        return r;
    struct proc *p = current_proc();
    ilock(ip);
    r = a[2] ? vfs_access(ip, (int)a[2], p->uid, p->gid) : 0;
    iunlockput(ip);
    return r;
}

/* ---- time ---- */

long do_clock_gettime(const u64 *a)
{
    struct timespec ts;
    u64 tb = platform.timebase;
    if (a[0] == CLOCK_REALTIME) {
        u64 ns = rtc_time_ns();
        ts.tv_sec = ns / 1000000000;
        ts.tv_nsec = ns % 1000000000;
    } else if (a[0] == CLOCK_MONOTONIC) {
        u64 t = rdtime();
        ts.tv_sec = t / tb;
        ts.tv_nsec = (t % tb) * 1000000000 / tb;
    } else {
        return -EINVAL;
    }
    return copy_to_user(a[1], &ts, sizeof(ts));
}

long do_gettimeofday(const u64 *a)
{
    u64 ns = rtc_time_ns();
    struct timeval tv = { ns / 1000000000, (ns % 1000000000) / 1000 };
    return a[0] ? copy_to_user(a[0], &tv, sizeof(tv)) : 0;
}

long do_nanosleep(const u64 *a)
{
    struct timespec req;
    if (copy_from_user(&req, a[0], sizeof(req)))
        return -EFAULT;
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000)
        return -EINVAL;
    struct proc *p = current_proc();
    u64 tb = platform.timebase;
    u64 now = rdtime();
    /*
     * A restarted call (after a stop/continue, or after an SA_RESTART
     * handler: rt_sigreturn passes the deadline on) sleeps only until the
     * original deadline, like Linux's restart_block.
     */
    u64 deadline = p->nanosleep_restarting ? p->nanosleep_deadline
                 : now + (u64)req.tv_sec * tb + (u64)req.tv_nsec * tb / 1000000000;
    p->nanosleep_restarting = false;
    if (deadline > now)
        sleep_ms(((deadline - now) * 1000 + tb - 1) / tb);
    if (!signal_pending(p))
        return 0;
    if (a[1]) {
        u64 left = deadline > rdtime() ? (deadline - rdtime()) * 1000000000 / tb : 0;
        struct timespec rem = { left / 1000000000, left % 1000000000 };
        copy_to_user(a[1], &rem, sizeof(rem));
    }
    p->nanosleep_deadline = deadline;
    return -ERESTARTSYS;                /* EINTR if a handler runs, else resume */
}
