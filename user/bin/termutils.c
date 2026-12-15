/*
 * termutils: terminal tools in one binary, chosen by argv[0] (the disk image
 * has /bin/<tool> as links to it):
 *   stty    show or change the terminal's settings, and its size
 *   tput    look up terminfo capabilities and send them
 *   clear   clear the screen
 *   reset   put the terminal and its settings back to sane
 *   resize  ask the terminal its size and tell the kernel (and the shell)
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <term.h>
#include <termios.h>
#include <unistd.h>

static const char *prog;

static void die(const char *fmt, const char *arg)
{
    fprintf(stderr, "%s: ", prog);
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    exit(1);
}

static int outc(int c)
{
    return putchar(c);
}

/* ================================================================ stty */

enum { IF, OF, CF, LF };

static const struct flag {
    const char *name;
    int field;
    tcflag_t bits, mask;        /* mask 0: just bits */
    int show;                   /* listed by -a (and by plain stty when not sane) */
} flags[] = {
    {"parenb", CF, PARENB, 0, 1}, {"parodd", CF, PARODD, 0, 1},
    {"cmspar", CF, CMSPAR, 0, 1},
    {"cs5", CF, CS5, CSIZE, 0}, {"cs6", CF, CS6, CSIZE, 0},
    {"cs7", CF, CS7, CSIZE, 0}, {"cs8", CF, CS8, CSIZE, 1},
    {"hupcl", CF, HUPCL, 0, 1}, {"hup", CF, HUPCL, 0, 0},
    {"cstopb", CF, CSTOPB, 0, 1}, {"cread", CF, CREAD, 0, 1},
    {"clocal", CF, CLOCAL, 0, 1}, {"crtscts", CF, CRTSCTS, 0, 1},

    {"ignbrk", IF, IGNBRK, 0, 1}, {"brkint", IF, BRKINT, 0, 1},
    {"ignpar", IF, IGNPAR, 0, 1}, {"parmrk", IF, PARMRK, 0, 1},
    {"inpck", IF, INPCK, 0, 1}, {"istrip", IF, ISTRIP, 0, 1},
    {"inlcr", IF, INLCR, 0, 1}, {"igncr", IF, IGNCR, 0, 1},
    {"icrnl", IF, ICRNL, 0, 1}, {"ixon", IF, IXON, 0, 1},
    {"ixoff", IF, IXOFF, 0, 1}, {"tandem", IF, IXOFF, 0, 0},
    {"iuclc", IF, IUCLC, 0, 1}, {"ixany", IF, IXANY, 0, 1},
    {"imaxbel", IF, IMAXBEL, 0, 1}, {"iutf8", IF, IUTF8, 0, 1},

    {"opost", OF, OPOST, 0, 1}, {"olcuc", OF, OLCUC, 0, 1},
    {"ocrnl", OF, OCRNL, 0, 1}, {"onlcr", OF, ONLCR, 0, 1},
    {"onocr", OF, ONOCR, 0, 1}, {"onlret", OF, ONLRET, 0, 1},
    {"ofill", OF, OFILL, 0, 1}, {"ofdel", OF, OFDEL, 0, 1},
    {"nl0", OF, NL0, NLDLY, 1}, {"nl1", OF, NL1, NLDLY, 0},
    {"cr0", OF, CR0, CRDLY, 1}, {"cr1", OF, CR1, CRDLY, 0},
    {"cr2", OF, CR2, CRDLY, 0}, {"cr3", OF, CR3, CRDLY, 0},
    {"tab0", OF, TAB0, TABDLY, 1}, {"tab1", OF, TAB1, TABDLY, 0},
    {"tab2", OF, TAB2, TABDLY, 0}, {"tab3", OF, TAB3, TABDLY, 0},
    {"bs0", OF, BS0, BSDLY, 1}, {"bs1", OF, BS1, BSDLY, 0},
    {"vt0", OF, VT0, VTDLY, 1}, {"vt1", OF, VT1, VTDLY, 0},
    {"ff0", OF, FF0, FFDLY, 1}, {"ff1", OF, FF1, FFDLY, 0},

    {"isig", LF, ISIG, 0, 1}, {"icanon", LF, ICANON, 0, 1},
    {"iexten", LF, IEXTEN, 0, 1}, {"echo", LF, ECHO, 0, 1},
    {"echoe", LF, ECHOE, 0, 1}, {"crterase", LF, ECHOE, 0, 0},
    {"echok", LF, ECHOK, 0, 1}, {"echonl", LF, ECHONL, 0, 1},
    {"noflsh", LF, NOFLSH, 0, 1}, {"xcase", LF, XCASE, 0, 1},
    {"tostop", LF, TOSTOP, 0, 1}, {"echoprt", LF, ECHOPRT, 0, 1},
    {"prterase", LF, ECHOPRT, 0, 0}, {"echoctl", LF, ECHOCTL, 0, 1},
    {"ctlecho", LF, ECHOCTL, 0, 0}, {"echoke", LF, ECHOKE, 0, 1},
    {"crtkill", LF, ECHOKE, 0, 0}, {"flusho", LF, FLUSHO, 0, 1},
    {"extproc", LF, EXTPROC, 0, 1},
};
#define NFLAGS (sizeof flags / sizeof flags[0])

static const struct cchar {
    const char *name;
    int index;
} cchars[] = {
    {"intr", VINTR}, {"quit", VQUIT}, {"erase", VERASE}, {"kill", VKILL},
    {"eof", VEOF}, {"eol", VEOL}, {"eol2", VEOL2}, {"swtch", VSWTC},
    {"start", VSTART}, {"stop", VSTOP}, {"susp", VSUSP}, {"rprnt", VREPRINT},
    {"werase", VWERASE}, {"lnext", VLNEXT}, {"discard", VDISCARD},
};
#define NCCHARS (sizeof cchars / sizeof cchars[0])

static const struct {
    speed_t code;
    unsigned long baud;
} speeds[] = {
    {B0, 0}, {B50, 50}, {B75, 75}, {B110, 110}, {B134, 134}, {B150, 150},
    {B200, 200}, {B300, 300}, {B600, 600}, {B1200, 1200}, {B1800, 1800},
    {B2400, 2400}, {B4800, 4800}, {B9600, 9600}, {B19200, 19200},
    {B38400, 38400}, {B57600, 57600}, {B115200, 115200}, {B230400, 230400},
    {B460800, 460800}, {B500000, 500000}, {B576000, 576000},
    {B921600, 921600}, {B1000000, 1000000}, {B1152000, 1152000},
    {B1500000, 1500000}, {B2000000, 2000000}, {B2500000, 2500000},
    {B3000000, 3000000}, {B3500000, 3500000}, {B4000000, 4000000},
};
#define NSPEEDS (sizeof speeds / sizeof speeds[0])

static unsigned long baud_of(speed_t s)
{
    for (size_t i = 0; i < NSPEEDS; i++)
        if (speeds[i].code == s) return speeds[i].baud;
    return 0;
}

static int speed_of(const char *arg, speed_t *out)
{
    char *end;
    unsigned long b = strtoul(arg, &end, 10);
    if (*end || end == arg) return -1;
    for (size_t i = 0; i < NSPEEDS; i++)
        if (speeds[i].baud == b) {
            *out = speeds[i].code;
            return 0;
        }
    return -1;
}

static tcflag_t *field_of(struct termios *t, int f)
{
    switch (f) {
    case IF: return &t->c_iflag;
    case OF: return &t->c_oflag;
    case CF: return &t->c_cflag;
    default: return &t->c_lflag;
    }
}

static int flag_on(const struct termios *t, const struct flag *f)
{
    tcflag_t v = *field_of((struct termios *)t, f->field);
    return f->mask ? (v & f->mask) == f->bits : (v & f->bits) != 0;
}

/* The settings `stty sane` makes: what the kernel starts with. */
static void make_sane(struct termios *t)
{
    static const cc_t cc[NCCS] = {
        [VINTR] = 003, [VQUIT] = 034, [VERASE] = 0177, [VKILL] = 025,
        [VEOF] = 004, [VMIN] = 1, [VTIME] = 0, [VSTART] = 021, [VSTOP] = 023,
        [VSUSP] = 032, [VREPRINT] = 022, [VDISCARD] = 017, [VWERASE] = 027,
        [VLNEXT] = 026,
    };
    t->c_iflag = BRKINT | ICRNL | IXON | IMAXBEL | IUTF8;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = (t->c_cflag & (CBAUD | CIBAUD)) | CS8 | CREAD | HUPCL | CLOCAL;
    t->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    memcpy(t->c_cc, cc, sizeof cc);
}

/* "^C", "^?", "<undef>", "M-a" */
static const char *cc_name(cc_t c)
{
    static char buf[8];
    if (c == _POSIX_VDISABLE) return "<undef>";
    if (c == 0177) return "^?";
    if (c < 040) {
        buf[0] = '^';
        buf[1] = c + '@';
        buf[2] = 0;
    } else if (c >= 0200) {
        snprintf(buf, sizeof buf, "M-%s", cc_name(c - 0200));
    } else {
        buf[0] = c;
        buf[1] = 0;
    }
    return buf;
}

static int parse_cc(const char *s, cc_t *out)
{
    if (!strcmp(s, "undef") || !strcmp(s, "^-") || !strcmp(s, "")) {
        *out = _POSIX_VDISABLE;
        return 0;
    }
    if (s[0] == '^' && s[1] && !s[2]) {
        *out = s[1] == '?' ? 0177 : (toupper((unsigned char)s[1]) & 037);
        return 0;
    }
    if (!s[1]) {
        *out = (unsigned char)s[0];
        return 0;
    }
    char *end;
    long v = strtol(s, &end, 0);
    if (*end || v < 0 || v > 255) return -1;
    *out = (cc_t)v;
    return 0;
}

/* Words go out with a line break whenever the next would pass the width. */
static int out_col, out_width;

static void word(const char *s, const char *sep)
{
    int len = (int)strlen(s) + (int)strlen(sep);
    if (out_col && out_col + len > out_width) {
        putchar('\n');
        out_col = 0;
    }
    printf("%s%s", s, sep);
    out_col += len;
}

static void endline(void)
{
    if (out_col) putchar('\n');
    out_col = 0;
}

static void show(int fd, const struct termios *t, int all)
{
    struct termios sane = *t;
    make_sane(&sane);
    struct winsize ws;
    int have_ws = ioctl(fd, TIOCGWINSZ, &ws) == 0;
    out_width = have_ws && ws.ws_col ? ws.ws_col : 80;
    if (out_width > 132) out_width = 132;
    char buf[64];

    unsigned long ob = baud_of(cfgetospeed(t)), ib = baud_of(cfgetispeed(t));
    if (ib != ob)
        snprintf(buf, sizeof buf, "ispeed %lu baud; ospeed %lu baud;", ib, ob);
    else
        snprintf(buf, sizeof buf, "speed %lu baud;", ob);
    word(buf, " ");
    if (all && have_ws) {
        snprintf(buf, sizeof buf, "rows %d; columns %d;", ws.ws_row, ws.ws_col);
        word(buf, " ");
    }
    word("line = 0;", "");
    endline();

    /* the control characters */
    int any = 0;
    for (size_t i = 0; i < NCCHARS; i++) {
        cc_t c = t->c_cc[cchars[i].index];
        if (!all && c == sane.c_cc[cchars[i].index]) continue;
        snprintf(buf, sizeof buf, "%s = %s;", cchars[i].name, cc_name(c));
        word(buf, " ");
        any = 1;
    }
    if (all || t->c_cc[VMIN] != sane.c_cc[VMIN] || t->c_cc[VTIME] != sane.c_cc[VTIME]) {
        if (all || !(t->c_lflag & ICANON)) {
            snprintf(buf, sizeof buf, "min = %d; time = %d;", t->c_cc[VMIN], t->c_cc[VTIME]);
            word(buf, "");
            any = 1;
        }
    }
    if (any) endline();

    /* the flags, a line per field */
    static const int order[] = {CF, IF, OF, LF};
    for (int k = 0; k < 4; k++) {
        int printed = 0;
        for (size_t i = 0; i < NFLAGS; i++) {
            const struct flag *f = &flags[i];
            if (f->field != order[k] || !f->show) continue;
            int on = flag_on(t, f);
            if (!all && on == flag_on(&sane, f)) continue;
            if (f->mask) {
                /* a multi-bit field: name the value it has */
                if (!all && (*field_of((struct termios *)t, f->field) & f->mask) ==
                                (*field_of(&sane, f->field) & f->mask))
                    continue;
                for (size_t j = 0; j < NFLAGS; j++)
                    if (flags[j].field == f->field && flags[j].mask == f->mask &&
                        flag_on(t, &flags[j])) {
                        word(flags[j].name, " ");
                        break;
                    }
            } else {
                snprintf(buf, sizeof buf, "%s%s", on ? "" : "-", f->name);
                word(buf, " ");
            }
            printed = 1;
        }
        if (printed) endline();
    }
}

static void show_g(const struct termios *t)
{
    printf("%lx:%lx:%lx:%lx", (unsigned long)t->c_iflag, (unsigned long)t->c_oflag,
           (unsigned long)t->c_cflag, (unsigned long)t->c_lflag);
    for (int i = 0; i < NCCS; i++)
        printf(":%x", t->c_cc[i]);
    putchar('\n');
}

static int parse_g(const char *s, struct termios *t)
{
    unsigned long v[4 + NCCS];
    int n = 0;
    const char *p = s;
    while (n < 4 + NCCS) {
        char *end;
        v[n++] = strtoul(p, &end, 16);
        if (end == p) return -1;
        if (*end == 0) break;
        if (*end != ':') return -1;
        p = end + 1;
    }
    if (n != 4 + NCCS) return -1;
    t->c_iflag = v[0];
    t->c_oflag = v[1];
    t->c_cflag = v[2];
    t->c_lflag = v[3];
    for (int i = 0; i < NCCS; i++)
        t->c_cc[i] = (cc_t)v[4 + i];
    return 0;
}

static int set_flag(struct termios *t, const char *arg)
{
    int neg = arg[0] == '-';
    const char *name = neg ? arg + 1 : arg;
    for (size_t i = 0; i < NFLAGS; i++) {
        const struct flag *f = &flags[i];
        if (strcmp(f->name, name)) continue;
        tcflag_t *v = field_of(t, f->field);
        if (f->mask) {
            if (neg) return -1;
            *v = (*v & ~f->mask) | f->bits;
        } else if (neg) {
            *v &= ~f->bits;
        } else {
            *v |= f->bits;
        }
        return 0;
    }
    return -1;
}

/* The combination settings; return 0 if arg was one. */
static int set_combo(struct termios *t, const char *arg)
{
    if (!strcmp(arg, "sane")) {
        make_sane(t);
    } else if (!strcmp(arg, "raw")) {
        t->c_iflag &= ~(IGNBRK | BRKINT | IGNPAR | PARMRK | INPCK | ISTRIP |
                        INLCR | IGNCR | ICRNL | IXON | IXOFF | IUCLC | IXANY | IMAXBEL);
        t->c_oflag &= ~OPOST;
        t->c_lflag &= ~(ISIG | ICANON | XCASE);
        t->c_cc[VMIN] = 1;
        t->c_cc[VTIME] = 0;
    } else if (!strcmp(arg, "-raw") || !strcmp(arg, "cooked")) {
        t->c_iflag |= BRKINT | IGNPAR | ISTRIP | ICRNL | IXON;
        t->c_oflag |= OPOST;
        t->c_lflag |= ISIG | ICANON;
        t->c_cc[VEOF] = 004;
        t->c_cc[VEOL] = _POSIX_VDISABLE;
    } else if (!strcmp(arg, "cbreak")) {
        t->c_lflag &= ~ICANON;
    } else if (!strcmp(arg, "-cbreak")) {
        t->c_lflag |= ICANON;
    } else if (!strcmp(arg, "nl")) {
        t->c_iflag &= ~(ICRNL | INLCR | IGNCR);
        t->c_oflag &= ~(OCRNL | ONLRET);
    } else if (!strcmp(arg, "-nl")) {
        t->c_iflag = (t->c_iflag | ICRNL) & ~(INLCR | IGNCR);
        t->c_oflag = (t->c_oflag | ONLCR) & ~(OCRNL | ONLRET);
    } else if (!strcmp(arg, "ek")) {
        t->c_cc[VERASE] = 0177;
        t->c_cc[VKILL] = 025;
    } else if (!strcmp(arg, "crt")) {
        t->c_lflag |= ECHOE | ECHOCTL | ECHOKE;
    } else if (!strcmp(arg, "dec")) {
        t->c_lflag |= ECHOE | ECHOCTL | ECHOKE;
        t->c_iflag &= ~IXANY;
        t->c_cc[VINTR] = 003;
        t->c_cc[VERASE] = 0177;
        t->c_cc[VKILL] = 025;
    } else if (!strcmp(arg, "evenp") || !strcmp(arg, "parity")) {
        t->c_cflag = (t->c_cflag & ~(PARODD | CSIZE)) | PARENB | CS7;
    } else if (!strcmp(arg, "oddp")) {
        t->c_cflag = (t->c_cflag & ~CSIZE) | PARENB | PARODD | CS7;
    } else if (!strcmp(arg, "-evenp") || !strcmp(arg, "-oddp") || !strcmp(arg, "-parity")) {
        t->c_cflag = (t->c_cflag & ~(PARENB | CSIZE)) | CS8;
    } else if (!strcmp(arg, "litout") || !strcmp(arg, "pass8")) {
        t->c_cflag = (t->c_cflag & ~(PARENB | CSIZE)) | CS8;
        t->c_iflag &= ~ISTRIP;
        if (arg[0] == 'l') t->c_oflag &= ~OPOST;
    } else if (!strcmp(arg, "-litout") || !strcmp(arg, "-pass8")) {
        t->c_cflag = (t->c_cflag & ~CSIZE) | PARENB | CS7;
        t->c_iflag |= ISTRIP;
        if (arg[1] == 'l') t->c_oflag |= OPOST;
    } else if (!strcmp(arg, "tabs")) {
        t->c_oflag = (t->c_oflag & ~TABDLY) | TAB0;
    } else if (!strcmp(arg, "-tabs")) {
        t->c_oflag = (t->c_oflag & ~TABDLY) | TAB3;
    } else if (!strcmp(arg, "lcase") || !strcmp(arg, "LCASE")) {
        t->c_lflag |= XCASE;
        t->c_iflag |= IUCLC;
        t->c_oflag |= OLCUC;
    } else if (!strcmp(arg, "-lcase") || !strcmp(arg, "-LCASE")) {
        t->c_lflag &= ~XCASE;
        t->c_iflag &= ~IUCLC;
        t->c_oflag &= ~OLCUC;
    } else {
        return -1;
    }
    return 0;
}

static int number(const char *s, long lo, long hi)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < lo || v > hi) die("invalid number: '%s'", s);
    return (int)v;
}

static int stty_main(int argc, char **argv)
{
    int fd = 0, all = 0, save = 0;
    const char *dev = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-a") || !strcmp(a, "--all")) all = 1;
        else if (!strcmp(a, "-g") || !strcmp(a, "--save")) save = 1;
        else if ((!strcmp(a, "-F") || !strcmp(a, "-f")) && i + 1 < argc) dev = argv[++i];
        else if (!strncmp(a, "--file=", 7)) dev = a + 7;
        else if (!strcmp(a, "--")) { i++; break; }
        else if (!strcmp(a, "--help")) {
            printf("usage: stty [-F device] [-a | -g | setting...]\n");
            return 0;
        } else break;
    }
    if (dev && (fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK)) < 0)
        die("%s: cannot open", dev);
    if (dev) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    struct termios t;
    if (tcgetattr(fd, &t) < 0) die("%s: not a terminal", dev ? dev : "standard input");

    if (i >= argc) {
        if (save) show_g(&t);
        else show(fd, &t, all);
        return 0;
    }
    if (all || save) die("%s", "the options for showing settings and changing them are exclusive");

    struct termios n = t;
    struct winsize ws;
    int ws_changed = 0;
    if (ioctl(fd, TIOCGWINSZ, &ws) < 0) memset(&ws, 0, sizeof ws);
    for (; i < argc; i++) {
        const char *a = argv[i];
        const char *next = i + 1 < argc ? argv[i + 1] : NULL;
        size_t c;
        speed_t sp;
        if (!strcmp(a, "size")) {
            if (ioctl(fd, TIOCGWINSZ, &ws) < 0) die("%s", "no window size");
            printf("%d %d\n", ws.ws_row, ws.ws_col);
            continue;
        }
        if (!strcmp(a, "speed")) {
            printf("%lu\n", baud_of(cfgetospeed(&n)));
            continue;
        }
        if (!strcmp(a, "rows") || !strcmp(a, "cols") || !strcmp(a, "columns")) {
            if (!next) die("missing argument to '%s'", a);
            int v = number(next, 0, 65535);
            if (a[0] == 'r') ws.ws_row = v;
            else ws.ws_col = v;
            ws_changed = 1;
            i++;
            continue;
        }
        if (!strcmp(a, "min") || !strcmp(a, "time")) {
            if (!next) die("missing argument to '%s'", a);
            n.c_cc[a[0] == 'm' ? VMIN : VTIME] = (cc_t)number(next, 0, 255);
            i++;
            continue;
        }
        if (!strcmp(a, "line")) {
            if (!next) die("missing argument to '%s'", a);
            i++;
            continue;
        }
        if (!strcmp(a, "ispeed") || !strcmp(a, "ospeed")) {
            if (!next || speed_of(next, &sp) < 0) die("invalid speed for '%s'", a);
            if (a[0] == 'i') cfsetispeed(&n, sp);
            else cfsetospeed(&n, sp);
            i++;
            continue;
        }
        if (speed_of(a, &sp) == 0) {
            cfsetispeed(&n, sp);
            cfsetospeed(&n, sp);
            continue;
        }
        for (c = 0; c < NCCHARS; c++)
            if (!strcmp(a, cchars[c].name)) break;
        if (c < NCCHARS) {
            cc_t v;
            if (!next || parse_cc(next, &v) < 0) die("invalid control character for '%s'", a);
            n.c_cc[cchars[c].index] = v;
            i++;
            continue;
        }
        if (set_flag(&n, a) == 0 || set_combo(&n, a) == 0)
            continue;
        if (strchr(a, ':') && parse_g(a, &n) == 0)
            continue;
        die("invalid argument '%s'", a);
    }
    if (memcmp(&n, &t, sizeof n) && tcsetattr(fd, TCSADRAIN, &n) < 0)
        die("%s", strerror(errno));
    if (ws_changed && ioctl(fd, TIOCSWINSZ, &ws) < 0)
        die("%s", strerror(errno));
    return 0;
}

/* ================================================================ tput */

static int setup(const char *type, int fd)
{
    int err;
    if (setupterm(type, fd, &err) == OK) return 0;
    if (!type) type = getenv("TERM");
    fprintf(stderr, "%s: unknown terminal \"%s\"\n", prog, type ? type : "");
    exit(3);
}

static int tput_init(int reset)
{
    static const char *caps[][2] = {{"is1", "rs1"}, {"is2", "rs2"}, {"is3", "rs3"}};
    for (int i = 0; i < 3; i++) {
        char *s = reset ? tigetstr(caps[i][1]) : NULL;
        if (!s) s = tigetstr(caps[i][0]);
        if (s) putp(s);
    }
    char *s = tigetstr("rmacs");
    if (s) putp(s);
    fflush(stdout);
    return 0;
}

static int tput_main(int argc, char **argv)
{
    const char *type = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "-T") && i + 1 < argc) type = argv[++i];
        else if (!strncmp(argv[i], "-T", 2)) type = argv[i] + 2;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else {
            fprintf(stderr, "usage: tput [-T type] capname [parameter...]\n");
            return 2;
        }
    }
    if (i >= argc) {
        fprintf(stderr, "usage: tput [-T type] capname [parameter...]\n");
        return 2;
    }
    setup(type, isatty(1) ? 1 : 2);
    const char *cap = argv[i++];
    if (!strcmp(cap, "init")) return tput_init(0);
    if (!strcmp(cap, "reset")) return tput_init(1);
    if (!strcmp(cap, "longname")) {
        printf("%s\n", longname());
        return 0;
    }
    /* termcap-style aliases people expect */
    if (!strcmp(cap, "columns")) cap = "cols";
    if (!strcmp(cap, "co")) cap = "cols";
    if (!strcmp(cap, "li")) cap = "lines";

    int n = tigetnum(cap);
    if (n != -1 || !strcmp(cap, "cols") || !strcmp(cap, "lines") || !strcmp(cap, "colors")) {
        printf("%d\n", n);
        return 0;
    }
    char *s = tigetstr(cap);
    if (s) {
        long p[9] = {0};
        for (int k = 0; k < 9 && i < argc; k++, i++) {
            char *end;
            long v = strtol(argv[i], &end, 10);
            p[k] = *end || end == argv[i] ? (long)argv[i] : v;
        }
        char *out = strchr(s, '%')
                        ? tparm(s, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8])
                        : s;
        tputs(out, 1, outc);
        fflush(stdout);
        return 0;
    }
    return tigetflag(cap) ? 0 : 1;
}

/* ================================================================ clear */

static int clear_main(int argc, char **argv)
{
    const char *type = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-T") && i + 1 < argc) type = argv[++i];
        else if (!strcmp(argv[i], "-x")) continue;
        else {
            fprintf(stderr, "usage: clear [-T type] [-x]\n");
            return 2;
        }
    }
    setup(type, 1);
    char *s = tigetstr("clear");
    if (!s) return 1;
    tputs(s, tigetnum("lines") > 0 ? tigetnum("lines") : 1, outc);
    fflush(stdout);
    return 0;
}

/* ================================================================ reset */

static int reset_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct termios t;
    if (tcgetattr(2, &t) == 0) {
        make_sane(&t);
        tcsetattr(2, TCSADRAIN, &t);
    }
    int err;
    if (setupterm(NULL, 2, &err) != OK)
        setupterm("dumb", 2, &err);
    const char *caps[][2] = {{"rs1", "is1"}, {"rs2", "is2"}, {"rs3", "is3"}};
    for (int i = 0; i < 3; i++) {
        char *s = tigetstr(caps[i][0]);
        if (!s) s = tigetstr(caps[i][1]);
        if (s) tputs(s, 1, outc);
    }
    char *s = tigetstr("rmacs");
    if (s) tputs(s, 1, outc);
    s = tigetstr("clear");
    if (s) tputs(s, 1, outc);
    fflush(stdout);
    return 0;
}

/* ================================================================ resize */

/* Ask the terminal where the cursor lands at the far corner. */
static int query_size(int fd, int *rows, int *cols)
{
    struct termios old, raw;
    if (tcgetattr(fd, &old) < 0) return -1;
    raw = old;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 20;
    tcsetattr(fd, TCSAFLUSH, &raw);
    static const char ask[] = "\0337\033[r\033[999;999H\033[6n\0338";
    write(fd, ask, sizeof ask - 1);
    char buf[32];
    int len = 0, ok = -1;
    while (len < (int)sizeof buf - 1) {
        char c;
        if (read(fd, &c, 1) != 1) break;
        buf[len++] = c;
        if (c == 'R') break;
    }
    buf[len] = 0;
    tcsetattr(fd, TCSADRAIN, &old);
    char *p = strstr(buf, "\033[");
    if (p && sscanf(p + 2, "%d;%dR", rows, cols) == 2 && *rows > 0 && *cols > 0)
        ok = 0;
    return ok;
}

static int resize_main(int argc, char **argv)
{
    int csh = 0, rows = 0, cols = 0, set = 0;
    const char *sh = getenv("SHELL");
    if (sh && strstr(sh, "csh")) csh = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-u")) csh = 0;
        else if (!strcmp(argv[i], "-c")) csh = 1;
        else if (!strcmp(argv[i], "-s") && i + 2 < argc) {
            rows = number(argv[i + 1], 1, 9999);
            cols = number(argv[i + 2], 1, 9999);
            set = 1;
            i += 2;
        } else {
            fprintf(stderr, "usage: resize [-u | -c] [-s rows columns]\n");
            return 2;
        }
    }
    int fd = open("/dev/tty", O_RDWR);
    if (fd < 0) fd = 0;
    if (set) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "\033[8;%d;%dt", rows, cols);
        write(fd, buf, n);
    }
    if (query_size(fd, &rows, &cols) < 0) {
        fprintf(stderr, "%s: the terminal did not report its size\n", prog);
        return 1;
    }
    struct winsize ws;
    if (ioctl(fd, TIOCGWINSZ, &ws) < 0) memset(&ws, 0, sizeof ws);
    ws.ws_row = rows;
    ws.ws_col = cols;
    ioctl(fd, TIOCSWINSZ, &ws);
    if (csh)
        printf("set noglob;\nsetenv COLUMNS '%d';\nsetenv LINES '%d';\nunset noglob;\n", cols, rows);
    else
        printf("COLUMNS=%d;\nLINES=%d;\nexport COLUMNS LINES;\n", cols, rows);
    return 0;
}

/* ================================================================ main */

int main(int argc, char **argv)
{
    prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (!strcmp(prog, "stty")) return stty_main(argc, argv);
    if (!strcmp(prog, "tput")) return tput_main(argc, argv);
    if (!strcmp(prog, "clear")) return clear_main(argc, argv);
    if (!strcmp(prog, "reset")) return reset_main(argc, argv);
    if (!strcmp(prog, "resize")) return resize_main(argc, argv);
    fprintf(stderr, "termutils: run me as one of: stty tput clear reset resize\n");
    return 2;
}
