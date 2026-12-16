/*
 * Checks for the pseudo-terminals (make test, stage "pseudo-terminals"):
 * compiled on the guest with tcc from the 9p share. Prints PTY PASS or the
 * failures.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            printf("FAIL line %d: %s (errno %d)\n", __LINE__, #cond, errno);    \
            failures++;                                                         \
        }                                                                       \
    } while (0)

/* Read from FD until WANT has arrived (or 2 s pass); true if it did. */
static int read_until(int fd, const char *want, char *got, int size)
{
    int n = 0;
    got[0] = 0;
    for (int tries = 0; tries < 20 && !strstr(got, want); tries++) {
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, 100) <= 0)
            continue;
        int r = (int)read(fd, got + n, (size_t)(size - 1 - n));
        if (r <= 0)
            break;
        n += r;
        got[n] = 0;
    }
    return strstr(got, want) != 0;
}

int main(void)
{
    char name[32], buf[256];
    int m, s;

    /* a pair: the slave's name, its node, ttyname */
    CHECK(openpty(&m, &s, name, NULL, NULL) == 0);
    CHECK(!strncmp(name, "/dev/ttyp", 9));
    CHECK(!strcmp(ptsname(m), name));
    CHECK(isatty(s) && isatty(m));
    CHECK(ttyname(s) && !strcmp(ttyname(s), name));
    struct stat st;
    CHECK(stat(name, &st) == 0 && S_ISCHR(st.st_mode));
    /* The slave is its opener's, mode 0620; chown moves it; fixed nodes refuse. */
    CHECK(st.st_uid == getuid() && (st.st_mode & 0777) == 0620);
    CHECK(chown(name, 1000, 1000) == 0 && stat(name, &st) == 0 && st.st_uid == 1000);
    CHECK(chmod("/dev/null", 0600) < 0 && errno == EPERM);

    /* TIOCSCTTY and TIOCSPGRP check what they are given. */
    pid_t kid = fork();
    if (kid == 0) {
        int bad = 0;
        setsid();
        bad |= ioctl(s, TIOCSCTTY, 0) != 0;
        int pg = -5;
        bad |= (ioctl(s, TIOCSPGRP, &pg) == 0 || errno != EINVAL) << 1;
        pg = 99999;
        bad |= (ioctl(s, TIOCSPGRP, &pg) == 0 || errno != ESRCH) << 2;
        pg = 1;                         /* init's group: another session */
        bad |= (ioctl(s, TIOCSPGRP, &pg) == 0 || errno != EPERM) << 3;
        pg = getpgrp();
        bad |= (ioctl(s, TIOCSPGRP, &pg) != 0) << 4;
        pid_t k2 = fork();
        if (k2 == 0) {                  /* another session may not take it */
            setsid();
            _exit(ioctl(s, TIOCSCTTY, 0) == 0 || errno != EPERM);
        }
        int st2 = 0;
        waitpid(k2, &st2, 0);
        bad |= (st2 != 0) << 5;
        _exit(bad);
    }
    int kst = -1;
    CHECK(waitpid(kid, &kst, 0) == kid);
    if (kst != 0)
        printf("ctty checks: %#x\n", kst);
    CHECK(kst == 0);

    /* the master types a line: the slave reads it, the master sees the echo */
    CHECK(write(m, "hello\r", 6) == 6);
    CHECK(read(s, buf, sizeof(buf)) == 6 && !memcmp(buf, "hello\n", 6));
    CHECK(read_until(m, "hello\r\n", buf, sizeof(buf)));

    /* the slave writes: ONLCR, and FIONREAD on the master */
    CHECK(write(s, "out\n", 4) == 4);
    int avail = 0;
    CHECK(ioctl(m, FIONREAD, &avail) == 0 && avail == 5);
    CHECK(read_until(m, "out\r\n", buf, sizeof(buf)));

    /* raw mode on the slave: bytes pass at once, ^C is a byte */
    struct termios t, raw;
    CHECK(tcgetattr(s, &t) == 0);
    raw = t;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
    CHECK(tcsetattr(s, TCSANOW, &raw) == 0);
    CHECK(write(m, "\003x", 2) == 2);
    CHECK(read(s, buf, sizeof(buf)) == 2 && buf[0] == 3 && buf[1] == 'x');

    /* the size, set on the master */
    struct winsize ws = { 33, 101, 0, 0 }, got;
    CHECK(ioctl(m, TIOCSWINSZ, &ws) == 0);
    CHECK(ioctl(s, TIOCGWINSZ, &got) == 0 && got.ws_row == 33 && got.ws_col == 101);

    /* a locked slave cannot be opened */
    int m2 = posix_openpt(O_RDWR);
    CHECK(m2 >= 0);
    char *n2 = ptsname(m2);
    CHECK(n2 && strcmp(n2, name));
    CHECK(open(n2, O_RDWR) < 0 && errno == EIO);
    CHECK(grantpt(m2) == 0 && unlockpt(m2) == 0);
    int s2 = open(n2, O_RDWR);
    CHECK(s2 >= 0);
    close(s2);
    close(m2);

    /* the slave closed: the master reads EIO; the pair is freed with both */
    close(s);
    CHECK(read(m, buf, sizeof(buf)) < 0 && errno == EIO);
    close(m);
    CHECK(access(name, F_OK) < 0);

    /* forkpty: a session leader with the slave as its terminal; closing the
       master hangs it up */
    pid_t pid = forkpty(&m, name, NULL, NULL);
    CHECK(pid >= 0);
    if (pid == 0) {
        printf("child sid=%d tty=%d fg=%d\n", getsid(0) == getpid(), isatty(0),
               tcgetpgrp(0) == getpid());
        fflush(stdout);
        for (;;)
            pause();
    }
    CHECK(read_until(m, "child sid=1 tty=1 fg=1", buf, sizeof(buf)));
    int fd = open("/dev/tty", O_RDWR);     /* (ours is the console) */
    CHECK(fd >= 0);
    close(fd);
    close(m);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP);

    printf(failures ? "PTY %d FAILURES\n" : "PTY PASS\n", failures);
    return failures != 0;
}
