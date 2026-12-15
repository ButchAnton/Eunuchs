/*
 * telnetd [-p port] [-l login]: remote logins on a pseudo-terminal (default
 * port 23; make run forwards localhost:2323 on the Mac to it). For each
 * connection a process of its own negotiates the telnet options (the server
 * echoes and suppresses go-ahead; the client sends its terminal type and
 * window size if it will), opens a pty pair and runs /bin/login -h ADDRESS
 * on the slave, in a session of its own with the slave as its controlling
 * terminal and TERM set to the client's terminal type. It then copies
 * between the connection and the master: what the client sends is typed on
 * the terminal (CR LF and CR NUL as CR, IAC IAC as 0xff, Interrupt Process
 * as ^C, window size changes as TIOCSWINSZ, so SIGWINCH), and what the
 * terminal prints goes back (0xff doubled). When either side ends, the
 * master is closed (the session gets SIGHUP), the login's utmp record is
 * marked dead and /var/log/wtmp gets the logout.
 *
 * There is no encryption: passwords cross the network as typed. This is
 * for a VM on your own machine.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

enum { SE = 240, NOP = 241, BRK = 243, IP = 244, AO = 245, AYT = 246, EC = 247, EL = 248,
       SB = 250, WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255 };
enum { O_ECHO = 1, O_SGA = 3, O_TTYPE = 24, O_NAWS = 31 };

static int sock = -1, master = -1;
static char term[32];
static struct winsize ws = { 24, 80, 0, 0 };
static bool ttype_asked, ttype_done;
static const char *login_path = "/bin/login";

static void on_child(int sig)
{
    (void)sig;                          /* only to interrupt accept, so we reap */
}

/* Session PID ended: its utmp record is dead; wtmp has the logout. */
static void logged_out(pid_t pid)
{
    struct utmp *u;
    setutent();
    while ((u = getutent()))
        if (u->ut_type == USER_PROCESS && u->ut_pid == pid) {
            struct utmp d = *u;
            d.ut_type = DEAD_PROCESS;
            d.ut_time = (long)time(0);
            memset(d.ut_user, 0, sizeof(d.ut_user));
            pututline(&d);
            updwtmp(WTMP_FILE, &d);
            break;
        }
    endutent();
}

static int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void send3(int cmd, int opt)
{
    unsigned char b[3] = { IAC, (unsigned char)cmd, (unsigned char)opt };
    write_all(sock, b, 3);
}

/* ---- what the client sends ---- */

static enum { S_DATA, S_CR, S_IAC, S_OPT, S_SB, S_SB_IAC } state;
static int opt_cmd;
static unsigned char sb[64];
static int sb_len;
static char pending[512];              /* typed before the terminal exists */
static int pending_len;

static void typed(const char *s, int n)
{
    if (master >= 0) {
        write_all(master, s, (size_t)n);
    } else {
        for (int i = 0; i < n && pending_len < (int)sizeof(pending); i++)
            pending[pending_len++] = s[i];
    }
}

static void negotiate(int cmd, int opt)
{
    if (cmd == WILL) {
        if (opt == O_TTYPE && !ttype_asked) {
            unsigned char b[] = { IAC, SB, O_TTYPE, 1, IAC, SE };   /* SEND */
            write_all(sock, b, sizeof(b));
            ttype_asked = true;
        } else if (opt != O_TTYPE && opt != O_NAWS && opt != O_SGA) {
            send3(DONT, opt);
        }
    } else if (cmd == WONT) {
        if (opt == O_TTYPE)
            ttype_done = true;          /* no terminal type coming */
    } else if (cmd == DO) {
        if (opt != O_ECHO && opt != O_SGA)
            send3(WONT, opt);
    }
}

static void suboption(void)
{
    if (sb_len >= 5 && sb[0] == O_NAWS) {
        struct winsize w = { (unsigned short)(sb[3] << 8 | sb[4]),
                             (unsigned short)(sb[1] << 8 | sb[2]), 0, 0 };
        if (w.ws_row && w.ws_col) {
            ws = w;
            if (master >= 0)
                ioctl(master, TIOCSWINSZ, &ws);
        }
    } else if (sb_len >= 2 && sb[0] == O_TTYPE && sb[1] == 0) {        /* IS */
        int n = 0;
        for (int i = 2; i < sb_len && n < (int)sizeof(term) - 1; i++)
            term[n++] = (char)tolower(sb[i]);
        term[n] = 0;
        ttype_done = true;
    }
}

static void from_client(const unsigned char *buf, int n)
{
    char out[1024];
    int o = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = buf[i];
        switch (state) {
        case S_CR:
            state = S_DATA;
            if (c == '\n' || c == 0)
                break;                  /* CR LF, CR NUL: the CR was enough */
            /* fall through */
        case S_DATA:
            if (c == IAC) {
                state = S_IAC;
            } else {
                out[o++] = (char)c;
                if (c == '\r')
                    state = S_CR;
            }
            break;
        case S_IAC:
            state = S_DATA;
            if (c == IAC) {
                out[o++] = (char)IAC;
            } else if (c >= WILL) {
                opt_cmd = c;
                state = S_OPT;
            } else if (c == SB) {
                sb_len = 0;
                state = S_SB;
            } else if (c == IP || c == BRK) {
                out[o++] = 3;           /* ^C */
            } else if (c == EC) {
                out[o++] = 0x7f;
            } else if (c == EL) {
                out[o++] = 0x15;        /* ^U */
            } else if (c == AYT) {
                write_all(sock, "\r\n[yes]\r\n", 9);
            }
            break;
        case S_OPT:
            state = S_DATA;
            negotiate(opt_cmd, c);
            break;
        case S_SB:
            if (c == IAC)
                state = S_SB_IAC;
            else if (sb_len < (int)sizeof(sb))
                sb[sb_len++] = c;
            break;
        case S_SB_IAC:
            if (c == IAC) {
                if (sb_len < (int)sizeof(sb))
                    sb[sb_len++] = c;
                state = S_SB;
            } else {
                suboption();            /* SE (or anything else: the end too) */
                state = S_DATA;
            }
            break;
        }
        if (o > (int)sizeof(out) - 4) {
            typed(out, o);
            o = 0;
        }
    }
    if (o)
        typed(out, o);
}

/* Read from the client for up to MS milliseconds; false at end of file. */
static bool read_client(int ms)
{
    struct pollfd p = { sock, POLLIN, 0 };
    if (poll(&p, 1, ms) <= 0)
        return true;
    unsigned char buf[512];
    ssize_t n = read(sock, buf, sizeof(buf));
    if (n <= 0)
        return false;
    from_client(buf, (int)n);
    return true;
}

/* ---- one connection ---- */

static void session(const char *host)
{
    unsigned char hello[] = { IAC, DO, O_TTYPE, IAC, DO, O_NAWS, IAC, WILL, O_ECHO,
                              IAC, WILL, O_SGA, IAC, DO, O_SGA };
    if (write_all(sock, hello, sizeof(hello)) < 0)
        _exit(1);
    /* the answers: a client that does not speak telnet (nc) says nothing */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        long ms = (t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
        if (ttype_done || ms >= 2000 || (!ttype_asked && ms >= 500))
            break;
        if (!read_client(100))
            _exit(0);
    }

    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) {
        const char *m = "telnetd: no pseudo-terminal is free\r\n";
        write_all(sock, m, strlen(m));
        _exit(1);
    }
    if (pid == 0) {
        close(sock);
        signal(SIGCHLD, SIG_DFL);
        setenv("TERM", term[0] ? term : "vt100", 1);
        char *argv[] = { "login", "-h", (char *)host, NULL };
        execv(login_path, argv);
        fprintf(stderr, "telnetd: cannot run %s: %s\n", login_path, strerror(errno));
        _exit(127);
    }
    if (pending_len)
        write_all(master, pending, (size_t)pending_len);

    struct pollfd p[2] = { { sock, POLLIN, 0 }, { master, POLLIN, 0 } };
    for (;;) {
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (p[0].revents) {
            if (!read_client(0))
                break;
        }
        if (p[1].revents) {
            unsigned char buf[512], out[1024];
            ssize_t n = read(master, buf, sizeof(buf));
            if (n <= 0)
                break;                  /* EIO: the session closed the terminal */
            int o = 0;
            for (ssize_t i = 0; i < n; i++) {
                out[o++] = buf[i];
                if (buf[i] == IAC)
                    out[o++] = IAC;
            }
            if (write_all(sock, out, (size_t)o) < 0)
                break;
        }
    }
    close(master);                      /* hang up the session */
    shutdown(sock, SHUT_RDWR);
    close(sock);
    while (waitpid(pid, 0, 0) < 0 && errno == EINTR)
        ;
    logged_out(pid);
    _exit(0);
}

int main(int argc, char **argv)
{
    int port = 23;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-l") && i + 1 < argc)
            login_path = argv[++i];
        else {
            eprintf("usage: telnetd [-p port] [-l login]\n");
            return 2;
        }
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 4) < 0) {
        eprintf("telnetd: port %d: %s\n", port, strerror(errno));
        return 1;
    }
    printf("telnetd: telnet on port %d\n", port);
    fflush_stdout();
    signal(SIGCHLD, on_child);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(s, (struct sockaddr *)&peer, &pl);
        while (waitpid(-1, 0, WNOHANG) > 0)
            ;
        if (c < 0)
            continue;
        printf("telnetd: connection from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        fflush_stdout();
        if (fork() == 0) {
            close(s);
            sock = c;
            setsid();                   /* (the relay has no terminal) */
            session(inet_ntoa(peer.sin_addr));
        }
        close(c);
    }
}
