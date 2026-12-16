/*
 * Pseudo-terminals: posix_openpt, grantpt, unlockpt, ptsname (POSIX) and
 * openpty, forkpty, login_tty (BSD). /dev/ptmx hands out a free pair; its
 * slave is /dev/ttypN, N in hex (TIOCGPTN).
 */
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

int posix_openpt(int flags)
{
    return open("/dev/ptmx", flags);
}

/* The slave becomes the caller's (real ids), mode 0620. The kernel already
   gives it to the opener of /dev/ptmx; this matters after a setuid. */
int grantpt(int fd)
{
    char path[32];
    if (ptsname_r(fd, path, sizeof(path)))
        return -1;
    return chown(path, (int)getuid(), (int)getgid()) < 0 || chmod(path, 0620) < 0 ? -1 : 0;
}

int unlockpt(int fd)
{
    int zero = 0;
    return ioctl(fd, TIOCSPTLCK, &zero);
}

int ptsname_r(int fd, char *buf, size_t len)
{
    int n;
    if (ioctl(fd, TIOCGPTN, &n) < 0)
        return errno = ENOTTY;
    if (snprintf(buf, len, "/dev/ttyp%x", n) >= (int)len)
        return errno = ERANGE;
    return 0;
}

char *ptsname(int fd)
{
    static char name[16];
    return ptsname_r(fd, name, sizeof(name)) ? NULL : name;
}

int openpty(int *master, int *slave, char *name, const struct termios *t,
            const struct winsize *ws)
{
    char path[16];
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0)
        return -1;
    if (unlockpt(m) < 0 || ptsname_r(m, path, sizeof(path)))
        goto fail;
    int s = open(path, O_RDWR | O_NOCTTY);
    if (s < 0)
        goto fail;
    if (t)
        tcsetattr(s, TCSANOW, t);
    if (ws)
        ioctl(s, TIOCSWINSZ, ws);
    if (name)
        strcpy(name, path);
    *master = m;
    *slave = s;
    return 0;
fail:
    close(m);
    return -1;
}

/* A new session with FD as its controlling terminal and stdin, stdout and
   stderr. */
int login_tty(int fd)
{
    setsid();
    if (ioctl(fd, TIOCSCTTY, 0) < 0)
        return -1;
    tcsetpgrp(fd, getpid());
    for (int i = 0; i < 3; i++)
        if (fd != i && dup2(fd, i) < 0)
            return -1;
    if (fd > 2)
        close(fd);
    return 0;
}

pid_t forkpty(int *master, char *name, const struct termios *t, const struct winsize *ws)
{
    int m, s;
    if (openpty(&m, &s, name, t, ws) < 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(m);
        close(s);
        return -1;
    }
    if (pid == 0) {
        close(m);
        if (login_tty(s) < 0)
            _exit(1);
        return 0;
    }
    close(s);
    *master = m;
    return pid;
}
