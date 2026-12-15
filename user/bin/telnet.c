/*
 * telnet [-e char] host [port]: a telnet client (default port 23).
 *
 * It starts in line mode: the terminal edits and echoes a line, which is
 * sent with CR LF when you press Return (so it works with servers that are
 * not telnet servers, such as httpd). When the server offers to echo
 * (WILL ECHO), it switches to character mode: the terminal is raw, every
 * key goes at once (Return as CR NUL) and the server echoes. It sends its
 * terminal type ($TERM) and window size when asked, and the size again on
 * SIGWINCH. Other options are refused.
 *
 * The escape character, ^] unless -e gives another ("^X", "x", or "none"),
 * gives a "telnet> " prompt: "quit" (or "q", "close") ends the connection;
 * an empty line goes back to it. (On the Eunuchs console ^] enters the
 * kernel monitor instead: use -e there.)
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

enum { SE = 240, SB = 250, WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255 };
enum { O_ECHO = 1, O_SGA = 3, O_TTYPE = 24, O_NAWS = 31 };

static int sock;
static bool tty, have_saved, char_mode, naws;
static struct termios saved;
static volatile sig_atomic_t winched;
static int escape_char = 0x1d;          /* ^]; -1: none */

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

/* Line mode: the terminal as it was. Character mode: raw. */
static void set_mode(bool chars)
{
    char_mode = chars;
    if (!tty)
        return;
    struct termios t = saved;
    if (chars) {
        t.c_iflag &= ~(tcflag_t)(ICRNL | INLCR | IGNCR | IXON | ISTRIP);
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
    }
    tcsetattr(0, TCSADRAIN, &t);
}

static void restore(void)
{
    if (have_saved)
        tcsetattr(0, TCSADRAIN, &saved);
}

static void send_naws(void)
{
    struct winsize ws;
    if (!naws || !tty || ioctl(0, TIOCGWINSZ, &ws) < 0)
        return;
    unsigned char b[16];
    int n = 0;
    b[n++] = IAC;
    b[n++] = SB;
    b[n++] = O_NAWS;
    unsigned char v[4] = { (unsigned char)(ws.ws_col >> 8), (unsigned char)ws.ws_col,
                           (unsigned char)(ws.ws_row >> 8), (unsigned char)ws.ws_row };
    for (int i = 0; i < 4; i++) {
        b[n++] = v[i];
        if (v[i] == IAC)
            b[n++] = IAC;
    }
    b[n++] = IAC;
    b[n++] = SE;
    write_all(sock, b, (size_t)n);
}

static void on_winch(int sig)
{
    (void)sig;
    winched = 1;
}

static void negotiate(int cmd, int opt)
{
    if (cmd == DO) {
        if (opt == O_TTYPE) {
            send3(WILL, O_TTYPE);
        } else if (opt == O_NAWS && tty) {
            send3(WILL, O_NAWS);
            naws = true;
            send_naws();
        } else {
            send3(WONT, opt);
        }
    } else if (cmd == WILL) {
        if (opt == O_ECHO) {
            send3(DO, O_ECHO);
            if (!char_mode)
                set_mode(true);
        } else if (opt == O_SGA) {
            send3(DO, O_SGA);
        } else {
            send3(DONT, opt);
        }
    } else if (cmd == WONT && opt == O_ECHO && char_mode) {
        set_mode(false);
    }
}

static void suboption(const unsigned char *sb, int n)
{
    if (n >= 2 && sb[0] == O_TTYPE && sb[1] == 1) {    /* SEND */
        const char *t = getenv("TERM");
        if (!t || !*t)
            t = "unknown";
        unsigned char b[64];
        int k = 0;
        b[k++] = IAC;
        b[k++] = SB;
        b[k++] = O_TTYPE;
        b[k++] = 0;                     /* IS */
        for (; *t && k < (int)sizeof(b) - 2; t++)
            b[k++] = (unsigned char)*t;
        b[k++] = IAC;
        b[k++] = SE;
        write_all(sock, b, (size_t)k);
    }
}

/* What the server sent: data to the terminal, commands answered. */
static void from_server(const unsigned char *buf, int n)
{
    static enum { D, I, OPT, S, SI } st;
    static int cmd;
    static unsigned char sb[64];
    static int sbn;
    unsigned char out[1024];
    int o = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = buf[i];
        switch (st) {
        case D:
            if (c == IAC)
                st = I;
            else
                out[o++] = c;
            break;
        case I:
            st = D;
            if (c == IAC)
                out[o++] = c;
            else if (c >= WILL) {
                cmd = c;
                st = OPT;
            } else if (c == SB) {
                sbn = 0;
                st = S;
            }
            break;
        case OPT:
            st = D;
            negotiate(cmd, c);
            break;
        case S:
            if (c == IAC)
                st = SI;
            else if (sbn < (int)sizeof(sb))
                sb[sbn++] = c;
            break;
        case SI:
            if (c == IAC) {
                if (sbn < (int)sizeof(sb))
                    sb[sbn++] = c;
                st = S;
            } else {
                suboption(sb, sbn);
                st = D;
            }
            break;
        }
        if (o > (int)sizeof(out) - 2) {
            write_all(1, out, (size_t)o);
            o = 0;
        }
    }
    if (o)
        write_all(1, out, (size_t)o);
}

/* ^]: a command. True to quit. */
static bool escape(void)
{
    bool was = char_mode;
    set_mode(false);
    for (;;) {
        printf("\r\ntelnet> ");
        fflush_stdout();
        char line[64];
        if (!fgets(line, sizeof(line), stdin))
            return true;
        line[strcspn(line, "\r\n")] = 0;
        if (!strcmp(line, "quit") || !strcmp(line, "q") || !strcmp(line, "close"))
            return true;
        if (!line[0])
            break;
        printf("commands: quit (q, close); an empty line goes back to the connection");
    }
    set_mode(was);
    return false;
}

/* What was typed: to the server, IAC doubled; in character mode Return is
   CR NUL, in line mode the line ends with CR LF. */
static bool from_user(const unsigned char *buf, int n)
{
    unsigned char out[1024];
    int o = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = buf[i];
        if (c == escape_char && tty) {
            write_all(sock, out, (size_t)o);
            o = 0;
            if (escape())
                return false;
            continue;
        }
        if (c == IAC) {
            out[o++] = IAC;
            out[o++] = IAC;
        } else if (c == '\r' && char_mode) {
            out[o++] = '\r';
            out[o++] = 0;
        } else if (c == '\n' && !char_mode) {
            out[o++] = '\r';
            out[o++] = '\n';
        } else {
            out[o++] = c;
        }
        if (o > (int)sizeof(out) - 4) {
            write_all(sock, out, (size_t)o);
            o = 0;
        }
    }
    write_all(sock, out, (size_t)o);
    return true;
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "-e")) {
        const char *e = argv[2];
        if (!strcmp(e, "none"))
            escape_char = -1;
        else if (e[0] == '^' && e[1])
            escape_char = e[1] == '?' ? 0x7f : (e[1] & 0x1f);
        else
            escape_char = (unsigned char)e[0];
        argv += 2;
        argc -= 2;
    }
    if (argc < 2 || argc > 3) {
        eprintf("usage: telnet [-e char] host [port]\n");
        return 2;
    }
    int port = argc > 2 ? atoi(argv[2]) : 23;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (resolve_host(argv[1], &a.sin_addr) < 0) {
        eprintf("telnet: %s: unknown host\n", argv[1]);
        return 1;
    }
    printf("Trying %s...\n", inet_ntoa(a.sin_addr));
    fflush_stdout();
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        eprintf("telnet: connect to %s port %d: %s\n", argv[1], port, strerror(errno));
        return 1;
    }
    printf("Connected to %s.\n", argv[1]);
    if (escape_char < 0)
        printf("No escape character.\n");
    else if (escape_char < 0x20 || escape_char == 0x7f)
        printf("Escape character is '^%c'.\n", escape_char == 0x7f ? '?' : escape_char + '@');
    else
        printf("Escape character is '%c'.\n", escape_char);
    fflush_stdout();

    tty = isatty(0) && tcgetattr(0, &saved) == 0;
    have_saved = tty;
    struct sigaction sa = { 0 };
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, 0);

    struct pollfd p[2] = { { 0, POLLIN, 0 }, { sock, POLLIN, 0 } };
    int status = 0;
    for (;;) {
        if (winched) {
            winched = 0;
            send_naws();
        }
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        unsigned char buf[512];
        if (p[1].revents) {
            ssize_t n = read(sock, buf, sizeof(buf));
            if (n <= 0) {
                restore();
                printf("\r\nConnection closed by foreign host.\n");
                break;
            }
            from_server(buf, (int)n);
        }
        if (p[0].revents) {
            ssize_t n = read(0, buf, sizeof(buf));
            if (n <= 0) {
                shutdown(sock, SHUT_WR);        /* end of input: let the server finish */
                p[0].fd = -1;
                continue;
            }
            if (!from_user(buf, (int)n)) {
                restore();
                printf("Connection closed.\n");
                break;
            }
        }
    }
    restore();
    close(sock);
    return status;
}
