/*
 * shadow.h (/etc/shadow), initgroups and getgrouplist, getpass, and utmp.h
 * (who is logged in, and the login history). The structures returned are
 * static, as with pwd.h.
 */
#include <fcntl.h>
#include <grp.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <utmp.h>

/* ---- shadow ---- */

static FILE *spf;
static char *spline;
static size_t spcap;
static struct spwd sp;

static long num(const char *s)
{
    return *s ? atol(s) : -1;
}

static struct spwd *sp_next(FILE *f)
{
    while (getline(&spline, &spcap, f) > 0) {
        char *fl[9], *p = spline;
        int n = 0;
        p[strcspn(p, "\n")] = 0;
        fl[n++] = p;
        while (n < 9 && (p = strchr(p, ':'))) {
            *p++ = 0;
            fl[n++] = p;
        }
        if (n < 2 || !*fl[0])
            continue;
        while (n < 9)
            fl[n++] = "";
        sp.sp_namp = fl[0];
        sp.sp_pwdp = fl[1];
        sp.sp_lstchg = num(fl[2]);
        sp.sp_min = num(fl[3]);
        sp.sp_max = num(fl[4]);
        sp.sp_warn = num(fl[5]);
        sp.sp_inact = num(fl[6]);
        sp.sp_expire = num(fl[7]);
        sp.sp_flag = (unsigned long)num(fl[8]);
        return &sp;
    }
    return 0;
}

void setspent(void)
{
    if (spf)
        rewind(spf);
}

void endspent(void)
{
    if (spf)
        fclose(spf);
    spf = 0;
}

struct spwd *getspent(void)
{
    if (!spf && !(spf = fopen("/etc/shadow", "re")))
        return 0;
    return sp_next(spf);
}

struct spwd *getspnam(const char *name)
{
    FILE *f = fopen("/etc/shadow", "re");
    if (!f)
        return 0;
    struct spwd *s;
    while ((s = sp_next(f)) && strcmp(s->sp_namp, name) != 0)
        ;
    fclose(f);
    return s;
}

/* ---- groups ---- */

int getgrouplist(const char *user, gid_t group, gid_t *groups, int *n)
{
    int k = 0, room = *n;
    if (k < room)
        groups[k] = group;
    k++;
    struct group *g;
    setgrent();
    while ((g = getgrent())) {
        if (g->gr_gid == group)
            continue;
        for (char **m = g->gr_mem; *m; m++) {
            if (!strcmp(*m, user)) {
                if (k < room)
                    groups[k] = g->gr_gid;
                k++;
                break;
            }
        }
    }
    endgrent();
    *n = k;
    return k <= room ? k : -1;
}

int initgroups(const char *user, gid_t group)
{
    gid_t g[16];
    int n = 16;
    if (getgrouplist(user, group, g, &n) < 0)
        n = 16;                         /* (the first 16) */
    return setgroups((size_t)n, g);
}

/* ---- getpass ---- */

char *getpass(const char *prompt)
{
    static char buf[128];
    int fd = open("/dev/tty", O_RDWR), own = fd >= 0;
    if (!own)
        fd = 0;
    struct termios old, t;
    int tio = tcgetattr(fd, &old) == 0;
    if (tio) {
        t = old;
        t.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
        t.c_lflag |= ICANON;
        tcsetattr(fd, TCSAFLUSH, &t);
    }
    write(own ? fd : 2, prompt, strlen(prompt));
    size_t n = 0;
    char c;
    long r;
    while ((r = read(fd, &c, 1)) == 1 && c != '\n' && c != '\r')
        if (n < sizeof(buf) - 1)
            buf[n++] = c;
    buf[n] = 0;
    if (tio) {
        tcsetattr(fd, TCSAFLUSH, &old);
        write(own ? fd : 2, "\n", 1);
    }
    if (own)
        close(fd);
    return r < 0 && !n ? 0 : buf;
}

/* ---- utmp ---- */

static int utfd = -1;
static struct utmp ut;

void setutent(void)
{
    if (utfd >= 0)
        lseek(utfd, 0, SEEK_SET);
}

void endutent(void)
{
    if (utfd >= 0)
        close(utfd);
    utfd = -1;
}

static int ut_open(void)
{
    if (utfd < 0) {
        utfd = open(UTMP_FILE, O_RDWR | O_CLOEXEC);
        if (utfd < 0)
            utfd = open(UTMP_FILE, O_RDONLY | O_CLOEXEC);
    }
    return utfd;
}

struct utmp *getutent(void)
{
    if (ut_open() < 0)
        return 0;
    return read(utfd, &ut, sizeof(ut)) == (long)sizeof(ut) ? &ut : 0;
}

struct utmp *pututline(const struct utmp *u)
{
    if (utfd < 0 && (utfd = open(UTMP_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0644)) < 0)
        return 0;
    lseek(utfd, 0, SEEK_SET);
    struct utmp r;
    long at = -1, free_at = -1, off = 0;
    while (read(utfd, &r, sizeof(r)) == (long)sizeof(r)) {
        if (r.ut_type != EMPTY && r.ut_type != DEAD_PROCESS
                ? (u->ut_line[0] && !strncmp(r.ut_line, u->ut_line, UT_LINESIZE)) ||
                  (u->ut_pid && r.ut_pid == u->ut_pid)
                : 0) {
            at = off;
            break;
        }
        if (free_at < 0 && (r.ut_type == EMPTY || r.ut_type == DEAD_PROCESS))
            free_at = off;
        off += (long)sizeof(r);
    }
    if (at < 0)
        at = free_at >= 0 ? free_at : off;
    lseek(utfd, at, SEEK_SET);
    if (write(utfd, u, sizeof(*u)) != (long)sizeof(*u))
        return 0;
    ut = *u;
    return &ut;
}

void updwtmp(const char *file, const struct utmp *u)
{
    int fd = open(file, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    write(fd, u, sizeof(*u));
    close(fd);
}
