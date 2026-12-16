/*
 * sshd [-p port] [-h hostkey]: the SSH server.
 *
 * At start it loads the host key, /etc/ssh/ssh_host_ed25519_key, making one
 * if there is none. Each connection gets a process of its own, which does
 * the key exchange and then user authentication:
 *
 *   publickey  an ssh-ed25519 key listed in ~USER/.ssh/authorized_keys
 *   password   checked against /etc/shadow; an empty or locked password
 *              never matches (so root, which ships without one, can only
 *              log in with a key until it is given a password)
 *
 * and then serves one session channel:
 *
 *   pty-req       a pseudo-terminal of the given type and size
 *   shell         with a pty, /bin/login -f (utmp, wtmp, the last login,
 *                 motd); without, the user's shell as a login shell
 *   exec          the user's shell -c COMMAND, on the pty if there is one
 *   window-change TIOCSWINSZ on the pty (so SIGWINCH)
 *   signal        kill(2) the command
 *
 * Without a pty the command's standard error comes back as extended data.
 * When the command has exited and its output is drained, the client gets
 * exit-status (or exit-signal), EOF and CLOSE. Flow control follows the
 * channel windows both ways. Other channel types (port forwarding),
 * global requests, agent and X11 forwarding are refused; rekeying ends the
 * connection.
 */
#include "ssh.h"
#include <arpa/inet.h>
#include <crypt.h>
#include <crypto.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

#define WINDOW (256 * 1024)            /* what the client may send before we adjust */

static struct key hostkey;
static char peer_host[64], conn_info[128];

struct user {
    char name[33], dir[128], shell[128];
    uid_t uid;
    gid_t gid;
};

static void on_child(int sig)
{
    (void)sig;                          /* only to interrupt accept and poll */
}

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

static void say(const char *fmt, const char *a, const char *b)
{
    printf("sshd: ");
    printf(fmt, a, b);
    printf("\n");
    fflush(stdout);
}

/* ---- authentication ---- */

static bool password_ok(const char *name, const char *pass)
{
    struct spwd *sp = getspnam(name);
    struct passwd *pw = getpwnam(name);
    const char *hash = sp ? sp->sp_pwdp : pw ? pw->pw_passwd : NULL;
    if (!hash || !*hash || *hash == '!' || *hash == '*' || !strcmp(hash, "x"))
        return false;
    const char *c = crypt(pass, hash);
    return c && strlen(c) == strlen(hash) && crypto_eq(c, hash, strlen(hash));
}

static bool key_authorized(const struct passwd *pw, const unsigned char pk[32])
{
    char path[256], line[1024];
    snprintf(path, sizeof(path), "%s/.ssh/authorized_keys", pw->pw_dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    bool ok = false;
    unsigned char k[32];
    while (!ok && fgets(line, sizeof(line), f))
        if (line[0] != '#' && parse_public_line(line, k) && crypto_eq(k, pk, 32))
            ok = true;
    fclose(f);
    return ok;
}

static void auth_failure(struct ssh *s)
{
    struct buf b = { 0 };
    buf_u8(&b, MSG_USERAUTH_FAILURE);
    buf_cstr(&b, "publickey,password");
    buf_u8(&b, 0);
    ssh_send(s, &b);
    buf_free(&b);
}

static void authenticate(struct ssh *s, struct user *u)
{
    struct buf p = { 0 }, b = { 0 };
    int failures = 0;
    for (;;) {
        ssh_recv(s, &p);
        struct rd r = { p.p + 1, p.len - 1, false };
        if (p.p[0] == MSG_SERVICE_REQUEST) {
            char *svc = rd_cstr(&r);
            if (strcmp(svc, "ssh-userauth")) {
                ssh_disconnect(s, 7, "service not available");
                exit(1);
            }
            buf_clear(&b);
            buf_u8(&b, MSG_SERVICE_ACCEPT);
            buf_cstr(&b, svc);
            ssh_send(s, &b);
            free(svc);
            continue;
        }
        if (p.p[0] != MSG_USERAUTH_REQUEST) {
            ssh_disconnect(s, 2, "expected an authentication request");
            exit(1);
        }
        char *name = rd_cstr(&r), *svc = rd_cstr(&r), *method = rd_cstr(&r);
        struct passwd *pw = getpwnam(name);
        bool ok = false;
        if (!strcmp(method, "password")) {
            unsigned change = rd_u8(&r);
            char *pass = rd_cstr(&r);
            ok = pw && !change && !r.bad && password_ok(name, pass);
            crypto_wipe(pass, strlen(pass));
            free(pass);
            say(ok ? "accepted password for %s from %s" : "failed password for %s from %s", name, peer_host);
            if (!ok)
                sleep(1);
        } else if (!strcmp(method, "publickey")) {
            unsigned has_sig = rd_u8(&r);
            char *alg = rd_cstr(&r);
            uint32_t blen;
            const unsigned char *blob = rd_str(&r, &blen);
            unsigned char pk[32];
            bool usable = !r.bad && !strcmp(alg, "ssh-ed25519") && blob_key(blob, blen, pk) && pw &&
                          key_authorized(pw, pk);
            if (usable && !has_sig) {   /* "would this key do?" */
                buf_clear(&b);
                buf_u8(&b, MSG_USERAUTH_PK_OK);
                buf_cstr(&b, alg);
                buf_str(&b, blob, blen);
                ssh_send(s, &b);
                free(alg);
                free(name), free(svc), free(method);
                continue;
            }
            if (usable) {
                uint32_t slen, n;
                const unsigned char *sigblob = rd_str(&r, &slen);
                struct rd sr = { sigblob, slen, false };
                const unsigned char *sig = NULL;
                if (rd_streq(&sr, "ssh-ed25519")) {
                    sig = rd_str(&sr, &n);
                    if (sr.bad || n != 64)
                        sig = NULL;
                }
                struct buf m = { 0 };
                buf_str(&m, s->session_id, 32);
                buf_u8(&m, MSG_USERAUTH_REQUEST);
                buf_cstr(&m, name);
                buf_cstr(&m, svc);
                buf_cstr(&m, "publickey");
                buf_u8(&m, 1);
                buf_cstr(&m, alg);
                buf_str(&m, blob, blen);
                ok = sig && !r.bad && ed25519_verify(sig, m.p, m.len, pk) == 0;
                buf_free(&m);
                if (ok) {
                    char *fp = key_fingerprint(pk);
                    char who[160];
                    snprintf(who, sizeof(who), "%s from %s", name, peer_host);
                    say("accepted publickey for %s (%s)", who, fp);
                    free(fp);
                }
            }
            free(alg);
        }
        if (ok && strcmp(svc, "ssh-connection"))
            ok = false;
        if (ok) {
            snprintf(u->name, sizeof(u->name), "%s", pw->pw_name);
            snprintf(u->dir, sizeof(u->dir), "%s", pw->pw_dir);
            snprintf(u->shell, sizeof(u->shell), "%s", *pw->pw_shell ? pw->pw_shell : "/bin/esh");
            u->uid = pw->pw_uid;
            u->gid = pw->pw_gid;
            buf_clear(&b);
            buf_u8(&b, MSG_USERAUTH_SUCCESS);
            ssh_send(s, &b);
            free(name), free(svc), free(method);
            buf_free(&p);
            buf_free(&b);
            return;
        }
        if (strcmp(method, "none") && ++failures >= 10) {
            ssh_disconnect(s, 14, "too many authentication failures");
            exit(1);
        }
        auth_failure(s);
        free(name), free(svc), free(method);
    }
}

/* ---- the session ---- */

static struct {
    uint32_t peer, peer_window, peer_max, my_window, consumed;
    bool open, started, pty, exited, eof_in, got_close;
    char term[64];
    struct winsize ws;
    pid_t pid;
    int status;
    int in, out, err;                   /* the command's stdin, stdout, stderr (ours) */
    struct buf pending;                 /* for its stdin */
} ch = { .in = -1, .out = -1, .err = -1 };

/* In the child: become the user, with a fresh environment. */
static void become(const struct user *u, const char *tty)
{
    if (tty) {                          /* the command's pseudo-terminal is the user's */
        chown(tty, u->uid, u->gid);
        chmod(tty, 0620);
    }
    if (initgroups(u->name, u->gid) < 0 || setgid(u->gid) < 0 || setuid(u->uid) < 0) {
        fprintf(stderr, "sshd: cannot become %s\n", u->name);
        _exit(1);
    }
    if (chdir(u->dir) < 0)
        chdir("/");
    static char env[8][192];
    static char *envp[9];
    snprintf(env[0], sizeof(env[0]), "HOME=%s", u->dir);
    snprintf(env[1], sizeof(env[1]), "USER=%s", u->name);
    snprintf(env[2], sizeof(env[2]), "LOGNAME=%s", u->name);
    snprintf(env[3], sizeof(env[3]), "SHELL=%s", u->shell);
    snprintf(env[4], sizeof(env[4]), "PATH=/bin");
    snprintf(env[5], sizeof(env[5]), "SSH_CONNECTION=%s", conn_info);
    snprintf(env[6], sizeof(env[6]), "TERM=%s", ch.term[0] ? ch.term : "dumb");
    snprintf(env[7], sizeof(env[7]), "SSH_TTY=%s", tty ? tty : "");
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (i != 7 || tty)
            envp[n++] = env[i];
    envp[n] = NULL;
    environ = envp;
}

static void run_shell(const struct user *u, const char *cmd)
{
    const char *base = strrchr(u->shell, '/') ? strrchr(u->shell, '/') + 1 : u->shell;
    char argv0[64];
    snprintf(argv0, sizeof(argv0), "-%s", base);
    if (cmd)
        execl(u->shell, base, "-c", cmd, (char *)0);
    else
        execl(u->shell, argv0, (char *)0);
    fprintf(stderr, "sshd: cannot run %s: %s\n", u->shell, strerror(errno));
    _exit(127);
}

static bool start(const struct user *u, const char *cmd)
{
    if (ch.pty) {
        int m, sl;
        char name[32];
        if (openpty(&m, &sl, name, NULL, &ch.ws) < 0)
            return false;
        pid_t pid = fork();
        if (pid < 0)
            return false;
        if (pid == 0) {
            close(m);
            login_tty(sl);
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);   /* ignored here, and that survives exec */
            if (!cmd) {                 /* a login: utmp, motd, the user's shell */
                setenv("TERM", ch.term[0] ? ch.term : "vt100", 1);
                execl("/bin/login", "login", "-h", peer_host, "-f", u->name, (char *)0);
                _exit(127);
            }
            become(u, name);
            run_shell(u, cmd);
        }
        close(sl);
        fcntl(m, F_SETFL, O_NONBLOCK);
        ch.in = ch.out = m;
        ch.pid = pid;
    } else {
        int in[2], out[2], err[2];
        if (pipe(in) < 0 || pipe(out) < 0 || pipe(err) < 0)
            return false;
        pid_t pid = fork();
        if (pid < 0)
            return false;
        if (pid == 0) {
            setsid();
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);   /* ignored here, and that survives exec */
            dup2(in[0], 0);
            dup2(out[1], 1);
            dup2(err[1], 2);
            for (int i = 0; i < 2; i++)
                close(in[i]), close(out[i]), close(err[i]);
            become(u, NULL);
            run_shell(u, cmd);
        }
        close(in[0]), close(out[1]), close(err[1]);
        fcntl(in[1], F_SETFL, O_NONBLOCK);
        ch.in = in[1];
        ch.out = out[0];
        ch.err = err[0];
        ch.pid = pid;
    }
    ch.started = true;
    return true;
}

static void reply(struct ssh *s, bool want, bool ok)
{
    if (!want)
        return;
    struct buf b = { 0 };
    buf_u8(&b, ok ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE);
    buf_u32(&b, ch.peer);
    ssh_send(s, &b);
    buf_free(&b);
}

static int signal_number(const char *name)
{
    static const struct { const char *n; int s; } t[] = {
        { "HUP", SIGHUP }, { "INT", SIGINT }, { "QUIT", SIGQUIT }, { "KILL", SIGKILL },
        { "TERM", SIGTERM }, { "USR1", SIGUSR1 }, { "USR2", SIGUSR2 }, { "ALRM", SIGALRM },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (!strcmp(name, t[i].n))
            return t[i].s;
    return 0;
}

static void channel_request(struct ssh *s, struct rd *r, const struct user *u)
{
    char *type = rd_cstr(r);
    bool want = rd_u8(r);
    if (!strcmp(type, "pty-req") && !ch.started) {
        char *term = rd_cstr(r);
        snprintf(ch.term, sizeof(ch.term), "%s", term);
        free(term);
        ch.ws.ws_col = (unsigned short)rd_u32(r);
        ch.ws.ws_row = (unsigned short)rd_u32(r);
        ch.ws.ws_xpixel = (unsigned short)rd_u32(r);
        ch.ws.ws_ypixel = (unsigned short)rd_u32(r);
        if (!ch.ws.ws_row || !ch.ws.ws_col)
            ch.ws.ws_row = 24, ch.ws.ws_col = 80;
        ch.pty = true;
        reply(s, want, !r->bad);
    } else if ((!strcmp(type, "shell") || !strcmp(type, "exec")) && !ch.started) {
        char *cmd = !strcmp(type, "exec") ? rd_cstr(r) : NULL;
        reply(s, want, !r->bad && start(u, cmd));
        free(cmd);
    } else if (!strcmp(type, "window-change")) {
        ch.ws.ws_col = (unsigned short)rd_u32(r);
        ch.ws.ws_row = (unsigned short)rd_u32(r);
        ch.ws.ws_xpixel = (unsigned short)rd_u32(r);
        ch.ws.ws_ypixel = (unsigned short)rd_u32(r);
        if (ch.pty && ch.out >= 0)
            ioctl(ch.out, TIOCSWINSZ, &ch.ws);
    } else if (!strcmp(type, "signal")) {
        char *name = rd_cstr(r);
        int sig = signal_number(name);
        if (sig && ch.started && !ch.exited)
            kill(ch.pty ? -ch.pid : ch.pid, sig);
        free(name);
    } else {
        reply(s, want, false);
    }
    free(type);
}

static void send_window(struct ssh *s)
{
    struct buf b = { 0 };
    buf_u8(&b, MSG_CHANNEL_WINDOW_ADJUST);
    buf_u32(&b, ch.peer);
    buf_u32(&b, ch.consumed);
    ssh_send(s, &b);
    buf_free(&b);
    ch.my_window += ch.consumed;
    ch.consumed = 0;
}

/* One message from the client. */
static void handle(struct ssh *s, struct buf *p, const struct user *u)
{
    struct rd r = { p->p + 1, p->len - 1, false };
    struct buf b = { 0 };
    switch (p->p[0]) {
    case MSG_IGNORE:
    case MSG_DEBUG:
    case MSG_UNIMPLEMENTED:
    case MSG_REQUEST_SUCCESS:
    case MSG_REQUEST_FAILURE:
        break;
    case MSG_DISCONNECT:
        ch.got_close = true;
        break;
    case MSG_KEXINIT:
        ssh_disconnect(s, 3, "rekeying is not supported");
        exit(1);
    case MSG_GLOBAL_REQUEST: {
        free(rd_cstr(&r));
        if (rd_u8(&r)) {
            buf_u8(&b, MSG_REQUEST_FAILURE);
            ssh_send(s, &b);
        }
        break;
    }
    case MSG_CHANNEL_OPEN: {
        char *type = rd_cstr(&r);
        uint32_t sender = rd_u32(&r), window = rd_u32(&r), max = rd_u32(&r);
        if (!strcmp(type, "session") && !ch.open && !r.bad) {
            ch.open = true;
            ch.peer = sender;
            ch.peer_window = window;
            ch.peer_max = max < MAX_DATA ? max : MAX_DATA;
            ch.my_window = WINDOW;
            buf_u8(&b, MSG_CHANNEL_OPEN_CONFIRMATION);
            buf_u32(&b, sender);
            buf_u32(&b, 0);
            buf_u32(&b, WINDOW);
            buf_u32(&b, MAX_DATA);
        } else {
            buf_u8(&b, MSG_CHANNEL_OPEN_FAILURE);
            buf_u32(&b, sender);
            buf_u32(&b, 1);             /* administratively prohibited */
            buf_cstr(&b, ch.open ? "one session per connection" : "only sessions are supported");
            buf_cstr(&b, "");
        }
        ssh_send(s, &b);
        free(type);
        break;
    }
    case MSG_CHANNEL_REQUEST:
        rd_u32(&r);
        channel_request(s, &r, u);
        break;
    case MSG_CHANNEL_DATA: {
        uint32_t n;
        rd_u32(&r);
        const unsigned char *d = rd_str(&r, &n);
        if (r.bad || n > ch.my_window) {
            ssh_disconnect(s, 2, "data beyond the window");
            exit(1);
        }
        ch.my_window -= n;
        if (ch.in >= 0)
            buf_put(&ch.pending, d, n);
        else
            ch.consumed += n;           /* nowhere to go: dropped, but the window moves on */
        break;
    }
    case MSG_CHANNEL_EOF:
        ch.eof_in = true;
        break;
    case MSG_CHANNEL_CLOSE:
        ch.got_close = true;
        break;
    case MSG_CHANNEL_WINDOW_ADJUST:
        rd_u32(&r);
        ch.peer_window += rd_u32(&r);
        break;
    default: {
        buf_u8(&b, MSG_UNIMPLEMENTED);
        buf_u32(&b, s->seq_in - 1);
        ssh_send(s, &b);
    }
    }
    buf_free(&b);
}

/* Output from the command to the client, as much as the window allows. */
static void forward(struct ssh *s, int *fd, bool err)
{
    unsigned char buf[MAX_DATA];
    size_t want = ch.peer_window < ch.peer_max ? ch.peer_window : ch.peer_max;
    if (want > sizeof(buf))
        want = sizeof(buf);
    if (!want)
        return;
    ssize_t n = read(*fd, buf, want);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {                       /* end (a pty's master reads EIO) */
        if (ch.pty)
            ch.in = -1;
        close(*fd);
        *fd = -1;
        return;
    }
    struct buf b = { 0 };
    buf_u8(&b, err ? MSG_CHANNEL_EXTENDED_DATA : MSG_CHANNEL_DATA);
    buf_u32(&b, ch.peer);
    if (err)
        buf_u32(&b, 1);                 /* SSH_EXTENDED_DATA_STDERR */
    buf_str(&b, buf, (size_t)n);
    ssh_send(s, &b);
    buf_free(&b);
    ch.peer_window -= (uint32_t)n;
}

static void finish(struct ssh *s)
{
    struct buf b = { 0 };
    buf_u8(&b, MSG_CHANNEL_REQUEST);
    buf_u32(&b, ch.peer);
    if (WIFSIGNALED(ch.status)) {
        static const char *names[] = { "", "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS",
                                       "FPE", "KILL", "USR1", "SEGV", "USR2", "PIPE", "ALRM", "TERM" };
        int sig = WTERMSIG(ch.status);
        buf_cstr(&b, "exit-signal");
        buf_u8(&b, 0);
        buf_cstr(&b, sig < 16 ? names[sig] : "TERM");
        buf_u8(&b, 0);
        buf_cstr(&b, "");
        buf_cstr(&b, "");
    } else {
        buf_cstr(&b, "exit-status");
        buf_u8(&b, 0);
        buf_u32(&b, (uint32_t)WEXITSTATUS(ch.status));
    }
    ssh_send(s, &b);
    buf_clear(&b);
    buf_u8(&b, MSG_CHANNEL_EOF);
    buf_u32(&b, ch.peer);
    ssh_send(s, &b);
    buf_clear(&b);
    buf_u8(&b, MSG_CHANNEL_CLOSE);
    buf_u32(&b, ch.peer);
    ssh_send(s, &b);
    buf_free(&b);
}

static void serve(struct ssh *s, const struct user *u)
{
    struct buf p = { 0 };
    bool finished = false;
    for (;;) {
        struct pollfd fds[4];
        int n = 0, isock = n, iout = -1, ierr = -1, iin = -1;
        fds[n++] = (struct pollfd){ s->fd, POLLIN, 0 };
        bool room = ch.peer_window > 0;
        if (ch.out >= 0 && room)
            iout = n, fds[n++] = (struct pollfd){ ch.out, POLLIN, 0 };
        if (ch.err >= 0 && room)
            ierr = n, fds[n++] = (struct pollfd){ ch.err, POLLIN, 0 };
        if (ch.in >= 0 && ch.pending.len)
            iin = n, fds[n++] = (struct pollfd){ ch.in, POLLOUT, 0 };
        int r = poll(fds, (nfds_t)n, ch.exited ? 100 : 1000);

        if (ch.started && !ch.exited && waitpid(ch.pid, &ch.status, WNOHANG) == ch.pid)
            ch.exited = true;
        if (r > 0 && fds[isock].revents) {
            int got = ssh_fill(s);
            if (got <= 0)
                break;
            while (ssh_next(s, &p))
                handle(s, &p, u);
        }
        if (iin >= 0 && r > 0 && fds[iin].revents && ch.in >= 0) {
            ssize_t w = write(ch.in, ch.pending.p, ch.pending.len);
            if (w > 0) {
                memmove(ch.pending.p, ch.pending.p + w, ch.pending.len - (size_t)w);
                ch.pending.len -= (size_t)w;
                ch.consumed += (uint32_t)w;
            } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                ch.consumed += (uint32_t)ch.pending.len;    /* the reader went away */
                ch.pending.len = 0;
            }
        }
        if (ch.open && ch.consumed >= WINDOW / 2)
            send_window(s);
        if (!ch.pty && ch.eof_in && ch.in >= 0 && !ch.pending.len) {
            close(ch.in);
            ch.in = -1;
        }
        if (iout >= 0 && r > 0 && fds[iout].revents && ch.out >= 0)
            forward(s, &ch.out, false);
        if (ierr >= 0 && r > 0 && fds[ierr].revents && ch.err >= 0)
            forward(s, &ch.err, true);
        /* the command is done: with a pty, its terminal may still be held
           by something it left running; once nothing more comes, hang up */
        if (ch.exited && ch.pty && ch.out >= 0 && r == 0) {
            close(ch.out);
            ch.out = ch.in = -1;
        }
        if (ch.exited && ch.out < 0 && ch.err < 0 && !finished) {
            finish(s);
            finished = true;
        }
        if (ch.got_close)
            break;
    }
    if (ch.started && !ch.exited) {
        kill(ch.pty ? -ch.pid : ch.pid, SIGHUP);
        if (ch.out >= 0)
            close(ch.out);
        waitpid(ch.pid, &ch.status, 0);
    }
    if (ch.started && ch.pty)
        logged_out(ch.pid);
    buf_free(&p);
}

static void connection(int fd, struct sockaddr_in *peer)
{
    struct sockaddr_in me;
    socklen_t ml = sizeof(me);
    getsockname(fd, (struct sockaddr *)&me, &ml);
    snprintf(peer_host, sizeof(peer_host), "%s", inet_ntoa(peer->sin_addr));
    char mine[32];
    snprintf(mine, sizeof(mine), "%s", inet_ntoa(me.sin_addr));
    snprintf(conn_info, sizeof(conn_info), "%s %d %s %d", peer_host, ntohs(peer->sin_port), mine,
             ntohs(me.sin_port));
    struct ssh s;
    ssh_init(&s, fd, true);
    s.hostkey = &hostkey;
    ssh_handshake(&s);
    struct user u;
    authenticate(&s, &u);
    serve(&s, &u);
    close(fd);
    exit(0);
}

static void load_hostkey(const char *path)
{
    char err[256];
    if (key_load(path, &hostkey, err, sizeof(err)) == 0)
        return;
    if (access(path, F_OK) == 0)
        die("%s", err);
    mkdir("/etc/ssh", 0755);
    random_bytes(hostkey.seed, 32);
    ed25519_public(hostkey.pk, hostkey.seed);
    char host[64] = "eunuchs";
    gethostname(host, sizeof(host));
    snprintf(hostkey.comment, sizeof(hostkey.comment), "root@%s", host);
    if (key_save(path, &hostkey) < 0)
        die("cannot write %s: %s", path, strerror(errno));
    char *fp = key_fingerprint(hostkey.pk);
    printf("sshd: made host key %s (%s)\n", path, fp);
    free(fp);
}

int sshd_main(int argc, char **argv)
{
    progname = "sshd";
    int port = 22;
    const char *keypath = "/etc/ssh/ssh_host_ed25519_key";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") && i + 1 < argc)
            keypath = argv[++i];
        else {
            fprintf(stderr, "usage: sshd [-p port] [-h hostkey]\n");
            return 2;
        }
    }
    load_hostkey(keypath);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 8) < 0)
        die("port %d: %s", port, strerror(errno));
    printf("sshd: listening on port %d\n", port);
    fflush(stdout);
    signal(SIGCHLD, on_child);
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(s, (struct sockaddr *)&peer, &pl);
        while (waitpid(-1, 0, WNOHANG) > 0)
            ;
        if (c < 0)
            continue;
        printf("sshd: connection from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        fflush(stdout);
        if (fork() == 0) {
            close(s);
            setsid();
            connection(c, &peer);
        }
        close(c);
    }
}
