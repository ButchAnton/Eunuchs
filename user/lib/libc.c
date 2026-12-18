/*
 * Minimal libc for Eunuchs user programs: syscall wrappers, stdio with
 * buffered stdout, a debugging-friendly malloc, and odds and ends.
 */
#include <dirent.h>
#include <errno.h>
#include <eunuchs.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/random.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <unistd.h>

int errno;

static long ret(long r)
{
    if (r < 0 && r > -4096) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

#define SC0(n)          __syscall((n), 0, 0, 0, 0, 0, 0)
#define SC1(n, a)       __syscall((n), (long)(a), 0, 0, 0, 0, 0)
#define SC2(n, a, b)    __syscall((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define SC3(n, a, b, c) __syscall((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define SC4(n, a, b, c, d) __syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define SC5(n, a, b, c, d, e) __syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

ssize_t read(int fd, void *buf, size_t n) { return ret(SC3(SYS_read, fd, buf, n)); }
ssize_t write(int fd, const void *buf, size_t n) { return ret(SC3(SYS_write, fd, buf, n)); }
/* Buffered stdio output is flushed first, or the child would write it again
   (a weak reference: programs without stdio don't pull it in). */
void __stdio_flush_all(void) __attribute__((weak));
pid_t fork(void)
{
    if (__stdio_flush_all)
        __stdio_flush_all();
    return ret(SC0(SYS_fork));
}
int execve(const char *p, char *const argv[], char *const envp[]) { return ret(SC3(SYS_execve, p, argv, envp)); }
int execv(const char *p, char *const argv[]) { return execve(p, argv, environ); }

/* A file the kernel won't run (no ELF header, no #! line) is taken to be a
   shell script, as execvp has always done: sh FILE ARGS. */
static int exec_script(const char *file, char *const argv[])
{
    int n = 0;
    while (argv[n])
        n++;
    char **v = malloc((n + 3) * sizeof(char *));
    if (!v)
        return -1;
    v[0] = (char *)"/bin/sh";
    v[1] = (char *)file;
    for (int i = 1; i <= n; i++)
        v[i + 1] = argv[i];             /* (argv[n] is the terminating null) */
    if (!n)
        v[2] = 0;
    execve("/bin/sh", v, environ);
    int e = errno;
    free(v);
    errno = e;
    return -1;
}

static int execv_or_script(const char *file, char *const argv[])
{
    execv(file, argv);
    return errno == ENOEXEC ? exec_script(file, argv) : -1;
}

int execvp(const char *file, char *const argv[])
{
    if (strchr(file, '/'))
        return execv_or_script(file, argv);
    const char *path = getenv("PATH");
    char buf[256];
    for (const char *p = path ? path : "/bin"; *p;) {
        const char *colon = strchr(p, ':');
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        snprintf(buf, sizeof(buf), "%.*s/%s", (int)n, p, file);
        execv_or_script(buf, argv);
        if (errno != ENOENT)
            return -1;
        p += n + (colon ? 1 : 0);
    }
    errno = ENOENT;
    return -1;
}

int pipe2(int fds[2], int flags) { return ret(SC2(SYS_pipe2, fds, flags)); }
int pipe(int fds[2]) { return pipe2(fds, 0); }

int fcntl(int fd, int cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    return ret(SC3(SYS_fcntl, fd, cmd, arg));
}

/* ---- terminal ---- */

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    long arg = va_arg(ap, long);
    va_end(ap);
    return ret(SC3(SYS_ioctl, fd, req, arg));
}

int tcgetattr(int fd, struct termios *t) { return ioctl(fd, TCGETS, t); }

int tcsetattr(int fd, int when, const struct termios *t)
{
    if (when != TCSANOW && when != TCSADRAIN && when != TCSAFLUSH) {
        errno = EINVAL;
        return -1;
    }
    return ioctl(fd, when == TCSAFLUSH ? TCSETSF : when == TCSADRAIN ? TCSETSW : TCSETS, t);
}

/* What POSIX's cfmakeraw (glibc's and the BSDs') does: no input or output
   processing, no echo, no signals, 8-bit characters, a byte at a time. */
void cfmakeraw(struct termios *t)
{
    t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~OPOST;
    t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

/* Speeds live in c_cflag (CBAUD; the input speed in CIBAUD, 0 meaning the
   same as the output's), as on Linux. */
speed_t cfgetospeed(const struct termios *t) { return t->c_cflag & CBAUD; }

speed_t cfgetispeed(const struct termios *t)
{
    speed_t in = (t->c_cflag & CIBAUD) >> 16;
    return in ? in : cfgetospeed(t);
}

static int valid_speed(speed_t s)
{
    return (s & ~CBAUD) == 0 && (!(s & CBAUDEX) || (s & 017) != 0);
}

int cfsetospeed(struct termios *t, speed_t s)
{
    if (!valid_speed(s)) {
        errno = EINVAL;
        return -1;
    }
    t->c_cflag = (t->c_cflag & ~CBAUD) | s;
    return 0;
}

int cfsetispeed(struct termios *t, speed_t s)
{
    if (s && !valid_speed(s)) {
        errno = EINVAL;
        return -1;
    }
    t->c_cflag = (t->c_cflag & ~CIBAUD) | (s << 16);
    return 0;
}

int cfsetspeed(struct termios *t, speed_t s)
{
    if (cfsetospeed(t, s) < 0)
        return -1;
    t->c_cflag &= ~CIBAUD;              /* input speed: the same */
    return 0;
}

int tcflush(int fd, int queue) { return ioctl(fd, TCFLSH, (long)queue); }
int tcdrain(int fd) { return ioctl(fd, TCSBRK, 1L); }
int tcflow(int fd, int action) { return ioctl(fd, TCXONC, (long)action); }
int tcsendbreak(int fd, int duration) { (void)duration; return ioctl(fd, TCSBRK, 0L); }

pid_t tcgetsid(int fd)
{
    int sid;
    return ioctl(fd, TIOCGSID, &sid) < 0 ? -1 : sid;
}

/* POSIX.1-2024 */
int tcgetwinsize(int fd, struct winsize *ws) { return ioctl(fd, TIOCGWINSZ, ws); }
int tcsetwinsize(int fd, const struct winsize *ws) { return ioctl(fd, TIOCSWINSZ, ws); }

pid_t tcgetpgrp(int fd)
{
    int pg;
    return ioctl(fd, TIOCGPGRP, &pg) < 0 ? -1 : pg;
}

int tcsetpgrp(int fd, pid_t pgrp)
{
    int pg = pgrp;
    return ioctl(fd, TIOCSPGRP, &pg);
}

int isatty(int fd)
{
    struct termios t;
    if (tcgetattr(fd, &t) == 0)
        return 1;
    if (errno != EBADF)
        errno = ENOTTY;
    return 0;
}

/* ---- credentials and modes ---- */

uid_t getuid(void) { return SC0(SYS_getuid); }
uid_t geteuid(void) { return SC0(SYS_geteuid); }
gid_t getgid(void) { return SC0(SYS_getgid); }
gid_t getegid(void) { return SC0(SYS_getegid); }
int setuid(uid_t uid) { return ret(SC1(SYS_setuid, uid)); }
int setgid(gid_t gid) { return ret(SC1(SYS_setgid, gid)); }
int getgroups(int size, gid_t list[]) { return ret(SC2(SYS_getgroups, size, list)); }
int setgroups(size_t size, const gid_t *list) { return ret(SC2(SYS_setgroups, size, list)); }
ssize_t getrandom(void *buf, size_t n, unsigned flags) { return ret(SC3(SYS_getrandom, buf, n, flags)); }
/* At most 256 bytes, all of them or an error (EIO). */
int getentropy(void *buf, size_t n)
{
    if (n > 256) {
        errno = EIO;
        return -1;
    }
    return getrandom(buf, n, 0) == (ssize_t)n ? 0 : -1;
}
int chmod(const char *path, int mode) { return ret(SC3(SYS_fchmodat, AT_FDCWD, path, mode)); }
int fchmod(int fd, int mode) { return ret(SC2(SYS_fchmod, fd, mode)); }
int umask(int mask) { return SC1(SYS_umask, mask); }
int chown(const char *path, int uid, int gid)
{
    return ret(SC5(SYS_fchownat, AT_FDCWD, path, uid, gid, 0));
}
int access(const char *path, int mode) { return ret(SC3(SYS_faccessat, AT_FDCWD, path, mode)); }

/* ---- time ---- */

int clock_gettime(int clock, struct timespec *ts) { return ret(SC2(SYS_clock_gettime, clock, ts)); }
int gettimeofday(struct timeval *tv, void *tz) { (void)tz; return ret(SC2(SYS_gettimeofday, tv, 0)); }
int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return ret(SC2(SYS_nanosleep, req, rem));
}

time_t time(time_t *t)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (t)
        *t = ts.tv_sec;
    return ts.tv_sec;
}

unsigned sleep(unsigned seconds)
{
    struct timespec req = { seconds, 0 }, rem = { 0, 0 };
    return nanosleep(&req, &rem) < 0 ? (unsigned)rem.tv_sec : 0;
}

struct tm *gmtime_r(const time_t *t, struct tm *tm)
{
    static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    time_t s = *t;
    long days = (long)(s / 86400);
    long rem = (long)(s % 86400);
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_min = (int)(rem % 3600 / 60);
    tm->tm_sec = (int)(rem % 60);
    tm->tm_wday = (int)((days + 4) % 7);            /* 1970-01-01 was a Thursday */
    int year = 1970;
    for (;;) {
        int leap = (year % 4 == 0 && year % 100) || year % 400 == 0;
        if (days < 365 + leap)
            break;
        days -= 365 + leap;
        year++;
    }
    tm->tm_year = year - 1900;
    tm->tm_yday = (int)days;
    int leap = (year % 4 == 0 && year % 100) || year % 400 == 0;
    int mon = 0;
    while (days >= mdays[mon] + (mon == 1 && leap)) {
        days -= mdays[mon] + (mon == 1 && leap);
        mon++;
    }
    tm->tm_mon = mon;
    tm->tm_mday = (int)days + 1;
    tm->tm_isdst = 0;
    tm->tm_gmtoff = 0;
    tm->tm_zone = "UTC";
    return tm;
}

/* ---- environment ---- */

char **environ;
static char *env_store[64];

char *getenv(const char *name)
{
    size_t n = strlen(name);
    for (char **e = environ; e && *e; e++)
        if (!strncmp(*e, name, n) && (*e)[n] == '=')
            return *e + n + 1;
    return 0;
}

/* Our copy of the environment (the kernel's is read-only to grow). */
static int own_environ(void)
{
    if (environ == env_store)
        return 0;
    int n = 0;
    for (char **e = environ; e && *e && n < 63; e++)
        env_store[n++] = *e;
    env_store[n] = 0;
    environ = env_store;
    return 0;
}

int unsetenv(const char *name)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    own_environ();
    size_t n = strlen(name);
    for (char **e = environ; *e; e++) {
        if (!strncmp(*e, name, n) && (*e)[n] == '=') {
            char **d = e;
            do
                d[0] = d[1];
            while (*d++);
            return 0;
        }
    }
    return 0;
}

/* Put ENTRY ("NAME=value", NAME being its first NLEN bytes) in the
   environment, in place of any NAME there was. */
static int env_put(char *entry, size_t nlen)
{
    own_environ();
    int n = 0;
    for (; environ[n]; n++) {
        if (!strncmp(environ[n], entry, nlen) && environ[n][nlen] == '=') {
            environ[n] = entry;
            return 0;
        }
    }
    if (n >= 63) {
        errno = ENOMEM;
        return -1;
    }
    environ[n] = entry;
    environ[n + 1] = 0;
    return 0;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (getenv(name) && !overwrite)
        return 0;
    size_t size = strlen(name) + strlen(value) + 2;
    char *s = malloc(size);
    if (!s)
        return -1;                      /* (errno is ENOMEM) */
    snprintf(s, size, "%s=%s", name, value);
    if (env_put(s, strlen(name)) < 0) {
        free(s);
        return -1;
    }
    return 0;
}

/* The string itself becomes part of the environment: changing it later
   changes the variable. Without an '=', NAME is removed (as glibc does). */
int putenv(char *s)
{
    char *eq = strchr(s, '=');
    if (!eq) {
        unsetenv(s);
        return 0;
    }
    if (eq == s) {
        errno = EINVAL;
        return -1;
    }
    return env_put(s, (size_t)(eq - s));
}
pid_t getpid(void) { return SC0(SYS_getpid); }
pid_t getppid(void) { return SC0(SYS_getppid); }
int sched_yield(void) { return ret(SC0(SYS_sched_yield)); }
int kill(pid_t pid, int sig) { return ret(SC2(SYS_kill, pid, sig)); }
unsigned sleep_ms(unsigned long ms) { return ret(SC1(SYS_sleep_ms, ms)); }
unsigned long uptime_ms(void) { return SC0(SYS_uptime_ms); }
int reboot(int how) { return ret(SC1(SYS_reboot, (unsigned)how)); }
pid_t waitpid(pid_t pid, int *st, int opt) { return ret(__syscall(SYS_wait4, pid, (long)st, opt, 0, 0, 0)); }
pid_t wait(int *st) { return waitpid(-1, st, 0); }
pid_t wait4(pid_t pid, int *st, int opt, struct rusage *ru)
{
    return ret(__syscall(SYS_wait4, pid, (long)st, opt, (long)ru, 0, 0));
}
pid_t wait3(int *st, int opt, struct rusage *ru) { return wait4(-1, st, opt, ru); }
int getrusage(int who, struct rusage *ru) { return ret(SC2(SYS_getrusage, who, ru)); }
clock_t times(struct tms *buf) { return ret(SC1(SYS_times, buf)); }
int munmap(void *a, size_t n) { return ret(SC2(SYS_munmap, a, n)); }
int mprotect(void *a, size_t n, int prot) { return ret(SC3(SYS_mprotect, a, n, prot)); }
int msync(void *a, size_t n, int flags) { return ret(SC3(SYS_msync, a, n, flags)); }
int mincore(void *a, size_t n, unsigned char *vec) { return ret(SC3(SYS_mincore, a, n, vec)); }
int swapon(const char *vol, int flags) { return ret(SC2(SYS_swapon, vol, flags)); }
int swapoff(const char *vol) { return ret(SC1(SYS_swapoff, vol)); }

void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    long r = __syscall(SYS_mmap, (long)addr, len, prot, flags, fd, off);
    return ret(r) == -1 ? MAP_FAILED : (void *)r;
}

void _exit(int status)
{
    SC1(SYS_exit, status);
    for (;;)
        ;
}

static char *cur_brk;

int brk(void *addr)
{
    char *r = (char *)SC1(SYS_brk, addr);
    cur_brk = r;
    if (r != addr) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

void *sbrk(long inc)
{
    if (!cur_brk)
        cur_brk = (char *)SC1(SYS_brk, 0);
    char *old = cur_brk;
    if (inc && brk(old + inc) < 0)
        return (void *)-1;
    return old;
}

void dbg_mark(const char *m) { SC2(SYS_debug, DBG_MARK, m); }
int dbg_profile(int op, long arg) { return (int)ret(SC3(SYS_debug, DBG_PROFILE, op, arg)); }
void dbg_break(void) { SC1(SYS_debug, DBG_BREAK); }
void dbg_strace(int mode) { SC2(SYS_debug, DBG_STRACE, mode); }
void dbg_ps(void) { SC1(SYS_debug, DBG_PS); }
void dbg_files(void) { SC1(SYS_debug, DBG_FILES); }
int dbg_fscrash(const char *point) { return ret(SC2(SYS_debug, DBG_FSCRASH, point)); }

/* ---- files ---- */


int open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return ret(SC4(SYS_openat, AT_FDCWD, path, flags, mode));
}

int creat(const char *path, int mode) { return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode); }
int close(int fd) { return ret(SC1(SYS_close, fd)); }
long lseek(int fd, long off, int whence) { return ret(SC3(SYS_lseek, fd, off, whence)); }
int stat(const char *path, struct stat *st) { return ret(SC4(SYS_fstatat, AT_FDCWD, path, st, 0)); }
int lstat(const char *path, struct stat *st)
{
    return ret(SC4(SYS_fstatat, AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW));
}
int fstat(int fd, struct stat *st) { return ret(SC2(SYS_fstat, fd, st)); }
int mkdir(const char *path, int mode) { return ret(SC3(SYS_mkdirat, AT_FDCWD, path, mode)); }
int unlink(const char *path) { return ret(SC3(SYS_unlinkat, AT_FDCWD, path, 0)); }
int rmdir(const char *path) { return ret(SC3(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR)); }
int link(const char *a, const char *b) { return ret(SC5(SYS_linkat, AT_FDCWD, a, AT_FDCWD, b, 0)); }
int rename(const char *a, const char *b) { return ret(SC4(SYS_renameat, AT_FDCWD, a, AT_FDCWD, b)); }
int chdir(const char *path) { return ret(SC1(SYS_chdir, path)); }
int dup(int fd) { return ret(SC1(SYS_dup, fd)); }
int dup2(int a, int b) { return a == b ? b : ret(SC3(SYS_dup3, a, b, 0)); }
void sync(void) { SC0(SYS_sync); }

char *getcwd(char *buf, size_t size)
{
    return ret(SC2(SYS_getcwd, buf, size)) < 0 ? 0 : buf;
}

struct DIR {
    int fd;
    int pos, n;
    struct dirent ents[16];
};

DIR *opendir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return 0;
    DIR *d = malloc(sizeof(*d));
    if (!d) {
        close(fd);
        return 0;
    }
    d->fd = fd;
    d->pos = d->n = 0;
    return d;
}

struct dirent *readdir(DIR *d)
{
    if (d->pos == d->n) {
        long r = ret(SC3(SYS_getdents64, d->fd, d->ents, sizeof(d->ents)));
        if (r <= 0)
            return 0;
        d->n = (int)(r / sizeof(struct dirent));
        d->pos = 0;
    }
    return &d->ents[d->pos++];
}

int closedir(DIR *d)
{
    int r = close(d->fd);
    free(d);
    return r;
}
void dbg_vm(void) { SC1(SYS_debug, DBG_VM); }

/* ---- signals and job control ---- */

void __restore_rt(void);

int sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    struct sigaction k;
    if (act) {
        k = *act;
        k.sa_restorer = __restore_rt;
    }
    return ret(SC3(SYS_rt_sigaction, sig, act ? &k : 0, old));
}

sighandler_t signal(int sig, sighandler_t h)
{
    struct sigaction act = { .sa_handler = h }, old;
    return sigaction(sig, &act, &old) < 0 ? SIG_ERR : old.sa_handler;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    return ret(SC3(SYS_rt_sigprocmask, how, set, old));
}

int sigsuspend(const sigset_t *mask) { return ret(SC1(SYS_rt_sigsuspend, mask)); }

int pause(void)
{
    sigset_t cur;
    sigprocmask(SIG_BLOCK, 0, &cur);
    return sigsuspend(&cur);
}

int raise(int sig) { return kill(getpid(), sig); }

const char *strsignal(int sig)
{
    switch (sig) {
#define X(name, num, act, desc) case num: return desc;
        SIGNALS(X)
#undef X
    }
    return "Unknown signal";
}

int setpgid(pid_t pid, pid_t pgid) { return ret(SC2(SYS_setpgid, pid, pgid)); }
pid_t getpgid(pid_t pid) { return ret(SC1(SYS_getpgid, pid)); }
pid_t getpgrp(void) { return getpgid(0); }
pid_t setsid(void) { return ret(SC0(SYS_setsid)); }
pid_t getsid(pid_t pid) { return ret(SC1(SYS_getsid, pid)); }

char *strerror(int err)
{
    switch (err) {
#define X(name, num, desc) case num: return (char *)desc;
        ERRNOS(X)
#undef X
    }
    if (err == 0)
        return (char *)"Success";
    return (char *)"Unknown error";
}

/* ---- malloc ----
 * First-fit over an address-ordered free list on top of sbrk. free() merges
 * a block with free neighbours, so memory freed in a long-running program
 * (the shell) can be reused for bigger requests instead of fragmenting.
 *
 * Checks, like the kernel's slab debugging (MALLOC_CHECK_=0 in the
 * environment turns off the last three, for speed):
 *   - a header magic number: frees of bad pointers, double frees and
 *     overwritten headers;
 *   - a tail canary: the bytes from the end of the request to the end of
 *     the block (at least 8) are 0xfd, checked by free and realloc, so a
 *     write past the end is reported with its offset;
 *   - poison: free fills the block with 0x6b and malloc checks it is still
 *     there before handing the memory out again, so a write after free is
 *     reported;
 *   - delayed reuse: freed blocks wait in a quarantine (the last 64, up to
 *     256 KiB) before going back on the free list, so a use after free sees
 *     the poison instead of someone else's data. The quarantine is emptied
 *     when the heap would otherwise grow.
 * A problem ends the program with a message and status 134. */

#define MAGIC_USED 0xa110c8edUL
#define MAGIC_FREE 0xf4eeb10cUL
#define POISON 0x6b
#define CANARY 0xfd
#define QUARANTINE_N 64
#define QUARANTINE_BYTES (256 * 1024)

struct block {
    unsigned long magic;
    size_t size;            /* usable bytes */
    size_t req;             /* bytes asked for (used blocks); the rest is canary */
    struct block *next;     /* free list, in address order; the quarantine ring */
};

static struct block *free_list;
static size_t heap_used, heap_total;
static int checks = -1;     /* 1: canary, poison and quarantine (MALLOC_CHECK_ unset or not 0) */
static struct block *quarantine[QUARANTINE_N];
static int q_head, q_count;
static size_t q_bytes;

static void malloc_die(const char *what, void *p)
{
    fflush_stdout();
    fprintf_fd(2, "malloc: %s (%p) -- heap corruption or bad pointer\n", what, p);
    dbg_mark("malloc abort");
    _exit(134);
}

static int checking(void)
{
    if (checks < 0) {
        const char *e = getenv("MALLOC_CHECK_");
        checks = !(e && e[0] == '0' && !e[1]);
    }
    return checks;
}

static char *block_end(struct block *b)
{
    return (char *)(b + 1) + b->size;
}

/* Offset of the first byte of [p, p+n) that is not c, or -1. */
static long not_byte(const unsigned char *p, size_t n, int c)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != c)
            return (long)i;
    return -1;
}

static void check_canary(struct block *b, const char *op)
{
    long off = not_byte((unsigned char *)(b + 1) + b->req, b->size - b->req, CANARY);
    if (off >= 0) {
        fflush_stdout();
        fprintf_fd(2, "malloc: %s: write past the end of a %lu-byte block (%p): byte %lu "
                   "after its end was overwritten\n", op, (unsigned long)b->req, (void *)(b + 1),
                   (unsigned long)off);
        dbg_mark("malloc abort");
        _exit(134);
    }
}

static void check_poison(struct block *b, size_t n)
{
    long off = not_byte((unsigned char *)(b + 1), n, POISON);
    if (off >= 0) {
        fflush_stdout();
        fprintf_fd(2, "malloc: write after free at byte %lu of a freed %lu-byte block (%p)\n",
                   (unsigned long)off, (unsigned long)b->size, (void *)(b + 1));
        dbg_mark("malloc abort");
        _exit(134);
    }
}

/* Put a free block in the list (address order), merging with neighbours.
   A merged header becomes poison too, so the whole span checks. */
static void free_insert(struct block *b)
{
    struct block *prev = 0, *cur = free_list;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->magic = MAGIC_FREE;
    b->next = cur;
    if (prev)
        prev->next = b;
    else
        free_list = b;
    if (cur && block_end(b) == (char *)cur) {
        b->size += sizeof(struct block) + cur->size;
        b->next = cur->next;
        memset(cur, checks ? POISON : 0, sizeof(struct block));
    }
    if (prev && block_end(prev) == (char *)b) {
        prev->size += sizeof(struct block) + b->size;
        prev->next = b->next;
        memset(b, checks ? POISON : 0, sizeof(struct block));
    }
}

/* The oldest block in the quarantine goes back on the free list (its
   poison checked first: a late write after free shows up here). */
static void quarantine_release(void)
{
    int i = (q_head - q_count + QUARANTINE_N) % QUARANTINE_N;
    struct block *b = quarantine[i];
    q_count--;
    q_bytes -= b->size;
    check_poison(b, b->size);
    free_insert(b);
}

static void *take(struct block *b, size_t n, size_t req)
{
    if (checks && b->magic == MAGIC_FREE)
        check_poison(b, n);
    b->magic = MAGIC_USED;
    b->req = req;
    if (checks)
        memset((char *)(b + 1) + req, CANARY, b->size - req);
    heap_used += b->size;
    return b + 1;
}

static struct block *find_free(size_t n)
{
    struct block **pp = &free_list;
    for (struct block *b = free_list; b; pp = &b->next, b = b->next) {
        if (b->magic != MAGIC_FREE)
            malloc_die("free list corrupted", b);
        if (b->size >= n) {
            if (b->size - n >= sizeof(struct block) + 16) {    /* split: the rest keeps b's place */
                struct block *rest = (struct block *)((char *)(b + 1) + n);
                rest->magic = MAGIC_FREE;
                rest->size = b->size - n - sizeof(struct block);
                rest->next = b->next;
                *pp = rest;
                b->size = n;
            } else {
                *pp = b->next;
            }
            return b;
        }
    }
    return 0;
}

void *malloc(size_t req)
{
    if (req > ((size_t)1 << 40)) {
        errno = ENOMEM;
        return 0;
    }
    checking();
    size_t n = ((checks ? req + 8 : req) + 15) & ~15UL;    /* at least 8 canary bytes */
    if (!n)
        n = 16;
    struct block *b = find_free(n);
    while (!b && q_count) {             /* before growing the heap, reuse what waits */
        quarantine_release();
        b = find_free(n);
    }
    if (b)
        return take(b, n, req);
    /* Grow the heap by at least 4 KiB; the surplus becomes a free block. */
    size_t need = n + sizeof(struct block);
    size_t chunk = need < 4096 ? 4096 : need;
    b = sbrk((long)chunk);
    if (b == (void *)-1) {
        errno = ENOMEM;
        return 0;
    }
    heap_total += chunk;
    b->magic = MAGIC_USED;              /* fresh memory: no poison to check */
    b->size = n;
    if (chunk - need >= sizeof(struct block) + 16) {
        struct block *rest = (struct block *)((char *)(b + 1) + n);
        rest->size = chunk - need - sizeof(struct block);
        if (checks)
            memset(rest + 1, POISON, rest->size);
        free_insert(rest);
    } else {
        b->size = chunk - sizeof(struct block);
    }
    return take(b, n, req);
}

void free(void *p)
{
    if (!p)
        return;
    struct block *b = (struct block *)p - 1;
    if (b->magic == MAGIC_FREE)
        malloc_die("double free", p);
    if (b->magic != MAGIC_USED)
        malloc_die("free of a pointer malloc did not return", p);
    if (checks)
        check_canary(b, "free");
    memset(p, POISON, b->size);
    heap_used -= b->size;
    if (!checks) {
        free_insert(b);
        return;
    }
    b->magic = MAGIC_FREE;              /* a second free is caught while it waits */
    if (q_count == QUARANTINE_N)
        quarantine_release();
    quarantine[q_head] = b;
    q_head = (q_head + 1) % QUARANTINE_N;
    q_count++;
    q_bytes += b->size;
    while (q_bytes > QUARANTINE_BYTES && q_count > 1)
        quarantine_release();
}

void *calloc(size_t n, size_t size)
{
    if (size && n > ((size_t)-1) / size) {
        errno = ENOMEM;
        return 0;
    }
    void *p = malloc(n * size);
    if (p)
        memset(p, 0, n * size);
    return p;
}

void *realloc(void *p, size_t n)
{
    if (!p)
        return malloc(n);
    struct block *b = (struct block *)p - 1;
    if (b->magic != MAGIC_USED)
        malloc_die("realloc of a bad pointer", p);
    if (!n) {                           /* as glibc does: free it */
        free(p);
        return 0;
    }
    if (checks)
        check_canary(b, "realloc");
    if (b->size >= (checks ? n + 8 : n)) {     /* fits, canary and all */
        b->req = n;
        if (checks)
            memset((char *)p + n, CANARY, b->size - n);
        return p;
    }
    void *q = malloc(n);
    if (q) {
        memcpy(q, p, b->req < n ? b->req : n);
        free(p);
    }
    return q;
}

void malloc_stats(void)
{
    printf("malloc: %lu bytes in use, %lu bytes of heap\n",
           (unsigned long)heap_used, (unsigned long)heap_total);
}

/* ---- startup ---- */

int main(int argc, char **argv);

void __libc_start(int argc, char **argv, char **envp)
{
    environ = envp;
    exit(main(argc, argv));
}
