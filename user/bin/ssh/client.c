/*
 * ssh [-tTq] [-p port] [-l user] [-i identity] [-o option] [user@]host [command ...]
 *
 * Logs in to HOST and runs COMMAND there, or a login shell when there is
 * none. The server's host key is checked against ~/.ssh/known_hosts
 * (StrictHostKeyChecking: ask, the default, asks before adding a new
 * one; accept-new adds it; yes refuses it; no adds it and only warns about
 * a changed key). Authentication tries the identity (-i, else
 * ~/.ssh/id_ed25519) and then a password, three times, unless BatchMode.
 *
 * A shell gets a pseudo-terminal when standard input is a terminal (-t
 * asks for one with a command too; -tt even without a terminal; -T never);
 * the local terminal is then raw, window size changes are passed on, and
 * "~." at the start of a line disconnects. The exit status is the remote
 * command's, or 255 if the connection failed.
 */
#include "ssh.h"
#include <arpa/inet.h>
#include <crypto.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define WINDOW (256 * 1024)

static struct {
    const char *host, *user, *identity, *known_hosts;
    int port, want_tty;                 /* want_tty: -1 never, 0 if a terminal, 1 -t, 2 -tt */
    bool quiet, batch;
    enum { ASK, ACCEPT_NEW, STRICT, NO } strict;
    char command[4096];
    bool has_command;
} o = { .port = 22, .strict = ASK };

static char home[256];
static struct termios saved;
static bool raw;
static volatile sig_atomic_t winch;

static void restore(void)
{
    if (raw)
        tcsetattr(0, TCSAFLUSH, &saved);
    raw = false;
}

static void on_winch(int sig)
{
    (void)sig;
    winch = 1;
}

static int usage(void)
{
    fprintf(stderr, "usage: ssh [-tTq] [-p port] [-l user] [-i identity] [-o option] [user@]host [command ...]\n");
    return 255;
}

static void option(const char *opt)
{
    char name[64];
    const char *eq = strpbrk(opt, "= ");
    size_t n = eq ? (size_t)(eq - opt) : strlen(opt);
    if (n >= sizeof(name))
        n = sizeof(name) - 1;
    memcpy(name, opt, n);
    name[n] = 0;
    const char *v = eq ? eq + 1 : "";
    while (*v == ' ' || *v == '=')
        v++;
    if (!strcasecmp(name, "StrictHostKeyChecking")) {
        if (!strcasecmp(v, "yes"))
            o.strict = STRICT;
        else if (!strcasecmp(v, "accept-new"))
            o.strict = ACCEPT_NEW;
        else if (!strcasecmp(v, "no") || !strcasecmp(v, "off"))
            o.strict = NO;
        else
            o.strict = ASK;
    } else if (!strcasecmp(name, "UserKnownHostsFile"))
        o.known_hosts = v;
    else if (!strcasecmp(name, "BatchMode"))
        o.batch = !strcasecmp(v, "yes");
    else if (!strcasecmp(name, "Port"))
        o.port = atoi(v);
    else if (!strcasecmp(name, "User"))
        o.user = v;
    else if (!strcasecmp(name, "IdentityFile"))
        o.identity = v;
    else
        fprintf(stderr, "ssh: ignoring option %s\n", name);
}

/* ---- known hosts ---- */

static bool host_matches(const char *field, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = field; *p;) {
        size_t len = strcspn(p, ",");
        if (len == n && !strncmp(p, name, n))
            return true;
        p += len;
        if (*p == ',')
            p++;
    }
    return false;
}

static void check_host_key(struct ssh *s, const char *name)
{
    char path[300], line[1024];
    if (o.known_hosts)
        snprintf(path, sizeof(path), "%s", o.known_hosts);
    else
        snprintf(path, sizeof(path), "%s/.ssh/known_hosts", home);
    char *fp = key_fingerprint(s->server_pk);
    FILE *f = fopen(path, "r");
    int found = 0;                      /* 1 same key, -1 a different one */
    while (f && found != 1 && fgets(line, sizeof(line), f)) {
        char field[512];
        unsigned char pk[32];
        if (line[0] == '#' || sscanf(line, "%511s", field) != 1 || !host_matches(field, name))
            continue;
        if (!strstr(line, " ssh-ed25519 ") || !parse_public_line(line, pk))
            continue;
        found = crypto_eq(pk, s->server_pk, 32) ? 1 : -1;
    }
    if (f)
        fclose(f);
    if (found == 1) {
        free(fp);
        return;
    }
    if (found == -1) {
        fprintf(stderr, "@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n"
                        "@    WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!     @\n"
                        "@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n"
                        "The ED25519 key sent by %s is now %s;\n"
                        "%s holds a different one. Remove that line to accept the new key.\n",
                name, fp, path);
        if (o.strict != NO) {
            ssh_disconnect(s, 9, "host key changed");
            exit(255);
        }
        free(fp);
        return;
    }
    if (o.strict == STRICT) {
        fprintf(stderr, "ssh: no ED25519 host key is known for %s (%s); refusing to connect\n", name, fp);
        ssh_disconnect(s, 9, "host key not verifiable");
        exit(255);
    }
    if (o.strict == ASK) {
        char answer[16] = "";
        FILE *tty = fopen("/dev/tty", "r+");
        if (!tty || o.batch) {
            fprintf(stderr, "ssh: host key verification failed for %s (%s)\n", name, fp);
            ssh_disconnect(s, 9, "host key not verifiable");
            exit(255);
        }
        fprintf(tty, "The authenticity of host '%s' can't be established.\n"
                     "ED25519 key fingerprint is %s.\n"
                     "Are you sure you want to continue connecting (yes/no)? ", name, fp);
        fflush(tty);
        for (;;) {
            if (!fgets(answer, sizeof(answer), tty))
                answer[0] = 0;
            answer[strcspn(answer, "\r\n")] = 0;
            if (!strcmp(answer, "yes"))
                break;
            if (!strcmp(answer, "no") || !answer[0]) {
                fclose(tty);
                fprintf(stderr, "Host key verification failed.\n");
                ssh_disconnect(s, 9, "host key not accepted");
                exit(255);
            }
            fprintf(tty, "Please type 'yes' or 'no': ");
            fflush(tty);
        }
        fclose(tty);
    }
    if (!o.known_hosts) {
        char dir[300];
        snprintf(dir, sizeof(dir), "%s/.ssh", home);
        mkdir(dir, 0700);
    }
    f = fopen(path, "a");
    char *pub = key_public_line(s->server_pk, "");
    if (f) {
        fprintf(f, "%s %s\n", name, pub);
        fclose(f);
        if (!o.quiet)
            fprintf(stderr, "Warning: Permanently added '%s' (ED25519) to the list of known hosts.\n", name);
    }
    free(pub);
    free(fp);
}

/* ---- authentication ---- */

/* The answer to one request: true for success. Shows banners on the way. */
static int auth_reply(struct ssh *s, struct buf *p)
{
    for (;;) {
        ssh_recv(s, p);
        if (p->p[0] == MSG_USERAUTH_BANNER) {
            struct rd r = { p->p + 1, p->len - 1, false };
            uint32_t n;
            const unsigned char *msg = rd_str(&r, &n);
            if (!r.bad && !o.quiet)
                fwrite(msg, 1, n, stderr);
            continue;
        }
        if (p->p[0] == MSG_EXT_INFO)
            continue;
        return p->p[0];
    }
}

static bool try_key(struct ssh *s, const char *user, const struct key *k)
{
    struct buf m = { 0 }, blob = { 0 }, b = { 0 }, p = { 0 };
    key_blob(&blob, k->pk);
    buf_str(&m, s->session_id, 32);
    size_t skip = m.len;                /* the request is the signed data less the session id */
    buf_u8(&m, MSG_USERAUTH_REQUEST);
    buf_cstr(&m, user);
    buf_cstr(&m, "ssh-connection");
    buf_cstr(&m, "publickey");
    buf_u8(&m, 1);
    buf_cstr(&m, "ssh-ed25519");
    buf_str(&m, blob.p, blob.len);
    unsigned char sig[64];
    ed25519_sign(sig, m.p, m.len, k->seed, k->pk);
    buf_put(&b, m.p + skip, m.len - skip);
    struct buf sb = { 0 };
    buf_cstr(&sb, "ssh-ed25519");
    buf_str(&sb, sig, 64);
    buf_str(&b, sb.p, sb.len);
    ssh_send(s, &b);
    bool ok = auth_reply(s, &p) == MSG_USERAUTH_SUCCESS;
    buf_free(&m), buf_free(&blob), buf_free(&b), buf_free(&p), buf_free(&sb);
    return ok;
}

static bool try_password(struct ssh *s, const char *user, const char *pass)
{
    struct buf b = { 0 }, p = { 0 };
    buf_u8(&b, MSG_USERAUTH_REQUEST);
    buf_cstr(&b, user);
    buf_cstr(&b, "ssh-connection");
    buf_cstr(&b, "password");
    buf_u8(&b, 0);
    buf_cstr(&b, pass);
    ssh_send(s, &b);
    crypto_wipe(b.p, b.len);
    bool ok = auth_reply(s, &p) == MSG_USERAUTH_SUCCESS;
    buf_free(&b), buf_free(&p);
    return ok;
}

static void authenticate(struct ssh *s, const char *user)
{
    struct buf b = { 0 }, p = { 0 };
    buf_u8(&b, MSG_SERVICE_REQUEST);
    buf_cstr(&b, "ssh-userauth");
    ssh_send(s, &b);
    do
        ssh_recv(s, &p);
    while (p.p[0] == MSG_EXT_INFO);
    if (p.p[0] != MSG_SERVICE_ACCEPT)
        die("the server refused authentication");
    buf_free(&b), buf_free(&p);

    char path[300], err[256];
    struct key k;
    bool named = o.identity != NULL;
    if (named)
        snprintf(path, sizeof(path), "%s", o.identity);
    else
        snprintf(path, sizeof(path), "%s/.ssh/id_ed25519", home);
    if (key_load(path, &k, err, sizeof(err)) == 0) {
        bool ok = try_key(s, user, &k);
        crypto_wipe(k.seed, 32);
        if (ok)
            return;
    } else if (named)
        fprintf(stderr, "ssh: %s\n", err);
    if (!o.batch)
        for (int i = 0; i < 3; i++) {
            char prompt[200];
            snprintf(prompt, sizeof(prompt), "%s@%s's password: ", user, o.host);
            char *pass = getpass(prompt);
            if (!pass)
                break;
            bool ok = try_password(s, user, pass);
            crypto_wipe(pass, strlen(pass));
            if (ok)
                return;
            if (i < 2)
                fprintf(stderr, "Permission denied, please try again.\n");
        }
    fprintf(stderr, "%s@%s: Permission denied (publickey,password).\n", user, o.host);
    ssh_disconnect(s, 14, "no more authentication methods");
    exit(255);
}

/* ---- the session ---- */

static struct {
    uint32_t peer, peer_window, peer_max, my_window, consumed;
    int status;
    bool eof_out, closed;
} ch = { .status = 255 };

static void winsize_fields(struct buf *b)
{
    struct winsize ws = { 24, 80, 0, 0 };
    ioctl(0, TIOCGWINSZ, &ws);
    buf_u32(b, ws.ws_col ? ws.ws_col : 80);
    buf_u32(b, ws.ws_row ? ws.ws_row : 24);
    buf_u32(b, ws.ws_xpixel);
    buf_u32(b, ws.ws_ypixel);
}

static void open_session(struct ssh *s, bool pty)
{
    struct buf b = { 0 }, p = { 0 };
    buf_u8(&b, MSG_CHANNEL_OPEN);
    buf_cstr(&b, "session");
    buf_u32(&b, 0);
    buf_u32(&b, WINDOW);
    buf_u32(&b, MAX_DATA);
    ssh_send(s, &b);
    for (;;) {
        ssh_recv(s, &p);
        if (p.p[0] == MSG_GLOBAL_REQUEST) {     /* e.g. hostkeys-00@openssh.com */
            struct rd r = { p.p + 1, p.len - 1, false };
            free(rd_cstr(&r));
            if (rd_u8(&r)) {
                buf_clear(&b);
                buf_u8(&b, MSG_REQUEST_FAILURE);
                ssh_send(s, &b);
            }
            continue;
        }
        break;
    }
    struct rd r = { p.p + 1, p.len - 1, false };
    if (p.p[0] != MSG_CHANNEL_OPEN_CONFIRMATION)
        die("the server refused a session");
    rd_u32(&r);
    ch.peer = rd_u32(&r);
    ch.peer_window = rd_u32(&r);
    ch.peer_max = rd_u32(&r);
    if (ch.peer_max > MAX_DATA)
        ch.peer_max = MAX_DATA;
    ch.my_window = WINDOW;

    if (pty) {
        const char *term = getenv("TERM");
        buf_clear(&b);
        buf_u8(&b, MSG_CHANNEL_REQUEST);
        buf_u32(&b, ch.peer);
        buf_cstr(&b, "pty-req");
        buf_u8(&b, 0);
        buf_cstr(&b, term && *term ? term : "vt100");
        winsize_fields(&b);
        buf_str(&b, "", 1);             /* modes: just TTY_OP_END */
        b.p[b.len - 1] = 0;
        ssh_send(s, &b);
    }
    buf_clear(&b);
    buf_u8(&b, MSG_CHANNEL_REQUEST);
    buf_u32(&b, ch.peer);
    buf_cstr(&b, o.has_command ? "exec" : "shell");
    buf_u8(&b, 1);
    if (o.has_command)
        buf_cstr(&b, o.command);
    ssh_send(s, &b);
    buf_free(&b), buf_free(&p);
}

static void send_data(struct ssh *s, const void *d, size_t n)
{
    struct buf b = { 0 };
    buf_u8(&b, MSG_CHANNEL_DATA);
    buf_u32(&b, ch.peer);
    buf_str(&b, d, n);
    ssh_send(s, &b);
    buf_free(&b);
    ch.peer_window -= (uint32_t)n;
}

static void send_simple(struct ssh *s, int type)
{
    struct buf b = { 0 };
    buf_u8(&b, (unsigned)type);
    buf_u32(&b, ch.peer);
    ssh_send(s, &b);
    buf_free(&b);
}

static void write_all(int fd, const unsigned char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return;
        p += w;
        n -= (size_t)w;
    }
}

static void handle(struct ssh *s, struct buf *p)
{
    struct rd r = { p->p + 1, p->len - 1, false };
    struct buf b = { 0 };
    switch (p->p[0]) {
    case MSG_CHANNEL_DATA:
    case MSG_CHANNEL_EXTENDED_DATA: {
        uint32_t n, kind = 0;
        rd_u32(&r);
        if (p->p[0] == MSG_CHANNEL_EXTENDED_DATA)
            kind = rd_u32(&r);
        const unsigned char *d = rd_str(&r, &n);
        if (r.bad || n > ch.my_window)
            die("the server sent data beyond the window");
        ch.my_window -= n;
        write_all(kind == 1 ? 2 : 1, d, n);
        ch.consumed += n;
        if (ch.consumed >= WINDOW / 2) {
            buf_u8(&b, MSG_CHANNEL_WINDOW_ADJUST);
            buf_u32(&b, ch.peer);
            buf_u32(&b, ch.consumed);
            ssh_send(s, &b);
            ch.my_window += ch.consumed;
            ch.consumed = 0;
        }
        break;
    }
    case MSG_CHANNEL_WINDOW_ADJUST:
        rd_u32(&r);
        ch.peer_window += rd_u32(&r);
        break;
    case MSG_CHANNEL_EOF:
        break;
    case MSG_CHANNEL_CLOSE:
        if (!ch.closed)
            send_simple(s, MSG_CHANNEL_CLOSE);
        ch.closed = true;
        break;
    case MSG_CHANNEL_SUCCESS:
        break;
    case MSG_CHANNEL_FAILURE:
        restore();
        die("the server refused to start %s", o.has_command ? "the command" : "a shell");
        break;
    case MSG_CHANNEL_REQUEST: {
        rd_u32(&r);
        char *type = rd_cstr(&r);
        bool want = rd_u8(&r);
        if (!strcmp(type, "exit-status"))
            ch.status = (int)rd_u32(&r);
        else if (!strcmp(type, "exit-signal")) {
            char *sig = rd_cstr(&r);
            rd_u8(&r);
            char *msg = rd_cstr(&r);
            restore();
            fprintf(stderr, "ssh: remote command killed by signal %s%s%s\n", sig, *msg ? ": " : "", msg);
            free(sig), free(msg);
            ch.status = 255;
        }
        if (want) {
            buf_u8(&b, MSG_CHANNEL_FAILURE);
            buf_u32(&b, ch.peer);
            ssh_send(s, &b);
        }
        free(type);
        break;
    }
    case MSG_GLOBAL_REQUEST:
        free(rd_cstr(&r));
        if (rd_u8(&r)) {
            buf_u8(&b, MSG_REQUEST_FAILURE);
            ssh_send(s, &b);
        }
        break;
    case MSG_KEXINIT:
        restore();
        ssh_disconnect(s, 3, "rekeying is not supported");
        exit(255);
    case MSG_DISCONNECT:
        ch.closed = true;
        break;
    default:
        break;
    }
    buf_free(&b);
}

/* Keyboard input in a terminal session: "~." after a newline disconnects. */
static size_t escapes(struct ssh *s, unsigned char *in, size_t n, unsigned char *out)
{
    static int state = 1;               /* 1 at a line start, 2 after a ~ there */
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = in[i];
        if (state == 2) {
            state = 0;
            if (c == '.') {
                restore();
                fprintf(stderr, "Connection to %s closed.\n", o.host);
                ssh_disconnect(s, 11, "disconnected by user");
                exit(255);
            }
            if (c == '?') {
                fprintf(stderr, "\r\nSupported escape sequences:\r\n ~.  - terminate connection\r\n"
                                " ~?  - this message\r\n ~~  - send the escape character\r\n");
                state = 1;
                continue;
            }
            if (c != '~')
                out[m++] = '~';
        } else if (state == 1 && c == '~') {
            state = 2;
            continue;
        }
        out[m++] = c;
        state = (c == '\r' || c == '\n') ? 1 : 0;
    }
    return m;
}

static int session(struct ssh *s, bool pty)
{
    struct buf p = { 0 };
    bool in_open = true;
    if (pty && isatty(0)) {
        tcgetattr(0, &saved);
        struct termios t = saved;
        cfmakeraw(&t);
        tcsetattr(0, TCSAFLUSH, &t);
        raw = true;
        atexit(restore);
        signal(SIGWINCH, on_winch);
    }
    while (!ch.closed) {
        struct pollfd fds[2] = { { s->fd, POLLIN, 0 }, { 0, POLLIN, 0 } };
        int n = in_open && ch.peer_window > 0 ? 2 : 1;
        int r = poll(fds, (nfds_t)n, -1);
        if (winch) {
            winch = 0;
            struct buf b = { 0 };
            buf_u8(&b, MSG_CHANNEL_REQUEST);
            buf_u32(&b, ch.peer);
            buf_cstr(&b, "window-change");
            buf_u8(&b, 0);
            winsize_fields(&b);
            ssh_send(s, &b);
            buf_free(&b);
        }
        if (r <= 0)
            continue;
        if (fds[0].revents) {
            int got = ssh_fill(s);
            if (got <= 0)
                break;
            while (!ch.closed && ssh_next(s, &p))
                handle(s, &p);
        }
        if (n == 2 && fds[1].revents) {
            unsigned char in[MAX_DATA], out[2 * MAX_DATA];
            size_t want = ch.peer_window < ch.peer_max ? ch.peer_window : ch.peer_max;
            if (want > sizeof(in))
                want = sizeof(in);
            ssize_t got = read(0, in, want);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0) {
                send_simple(s, MSG_CHANNEL_EOF);
                in_open = false;
                continue;
            }
            size_t m = raw ? escapes(s, in, (size_t)got, out) : (size_t)got;
            const unsigned char *d = raw ? out : in;
            while (m) {                 /* "~x" may have grown it past one packet */
                size_t k = m < ch.peer_max ? m : ch.peer_max;
                send_data(s, d, k);
                d += k;
                m -= k;
            }
        }
    }
    restore();
    if (pty && !o.quiet)
        fprintf(stderr, "Connection to %s closed.\n", o.host);
    buf_free(&p);
    return ch.status;
}

int ssh_main(int argc, char **argv)
{
    progname = "ssh";
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) {
            i++;
            break;
        }
        for (int j = 1; a[j]; j++) {
            char c = a[j];
            if (c == 't')
                o.want_tty = o.want_tty > 0 ? 2 : 1;
            else if (c == 'T')
                o.want_tty = -1;
            else if (c == 'q')
                o.quiet = true;
            else if (strchr("plio", c)) {
                const char *v = a[j + 1] ? a + j + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v)
                    return usage();
                if (c == 'p')
                    o.port = atoi(v);
                else if (c == 'l')
                    o.user = v;
                else if (c == 'i')
                    o.identity = v;
                else
                    option(v);
                break;
            } else
                return usage();
        }
    }
    if (i >= argc)
        return usage();
    char dest[256];
    snprintf(dest, sizeof(dest), "%s", argv[i++]);
    char *at = strrchr(dest, '@');
    if (at) {
        *at = 0;
        o.user = dest;
        o.host = at + 1;
    } else
        o.host = dest;
    for (; i < argc; i++) {
        size_t len = strlen(o.command);
        snprintf(o.command + len, sizeof(o.command) - len, "%s%s", len ? " " : "", argv[i]);
        o.has_command = true;
    }

    struct passwd *pw = getpwuid(getuid());
    const char *h = getenv("HOME");
    snprintf(home, sizeof(home), "%s", h && *h ? h : pw ? pw->pw_dir : "/");
    if (!o.user)
        o.user = pw ? pw->pw_name : "root";

    bool pty;
    if (o.want_tty < 0)
        pty = false;
    else if (o.want_tty == 2)
        pty = true;
    else if (o.want_tty == 1 || !o.has_command) {
        pty = isatty(0);
        if (!pty && o.want_tty == 1 && !o.quiet)
            fprintf(stderr, "Pseudo-terminal will not be allocated because stdin is not a terminal.\n");
    } else
        pty = false;

    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)o.port) };
    if (resolve_host(o.host, &a.sin_addr) < 0) {
        fprintf(stderr, "ssh: could not resolve hostname %s\n", o.host);
        return 255;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        fprintf(stderr, "ssh: connect to host %s port %d: %s\n", o.host, o.port, strerror(errno));
        return 255;
    }
    signal(SIGPIPE, SIG_IGN);
    struct ssh s;
    ssh_init(&s, fd, false);
    ssh_handshake(&s);
    char name[300];
    if (o.port == 22)
        snprintf(name, sizeof(name), "%s", o.host);
    else
        snprintf(name, sizeof(name), "[%s]:%d", o.host, o.port);
    check_host_key(&s, name);
    authenticate(&s, o.user);
    open_session(&s, pty);
    int status = session(&s, pty);
    close(fd);
    return status;
}
