/* term.c: terminfo and termcap (see term.h and terminfo(3)).
 *
 * The database is /etc/terminfo in terminfo source form, parsed when
 * setupterm() runs: the entry whose names include the terminal's, with the
 * entries it names in use= merged under it. tparm() runs the terminfo
 * parameter language; tputs() writes a string, skipping padding.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <term.h>
#include <unistd.h>

#define MAXCAPS 320

struct cap {
    char name[10];
    char type;                  /* '!' boolean, '#' number, '=' string, '@' cancelled */
    int num;
    char *str;
};

struct terminal {
    char *names;                /* "xterm-256color|xterm with 256 colors" */
    char term[64];              /* the name it was asked for */
    int ncaps;
    struct cap caps[MAXCAPS];
};

TERMINAL *cur_term;
char ttytype[256];
char PC;
char *BC, *UP;
short ospeed;

/* The stand-in when there is no database: enough of xterm for curses. */
static const char builtin[] =
    "dumb|80-column dumb tty,\n\tam, cols#80, bel=^G, cr=\\r, cud1=\\n, ind=\\n,\n"
    "ansi-builtin|built-in ANSI terminal,\n"
    "\tam, bce, xenl, msgr, colors#8, pairs#64, cols#80, lines#24, it#8,\n"
    "\tbel=^G, blink=\\E[5m, bold=\\E[1m, civis=\\E[?25l, clear=\\E[H\\E[2J,\n"
    "\tcnorm=\\E[?25h, cr=\\r, csr=\\E[%i%p1%d;%p2%dr, cub=\\E[%p1%dD, cub1=^H,\n"
    "\tcud=\\E[%p1%dB, cud1=\\n, cuf=\\E[%p1%dC, cuf1=\\E[C,\n"
    "\tcup=\\E[%i%p1%d;%p2%dH, cuu=\\E[%p1%dA, cuu1=\\E[A, dch1=\\E[P, dim=\\E[2m,\n"
    "\tdl1=\\E[M, ed=\\E[J, el=\\E[K, home=\\E[H, ht=^I, il1=\\E[L, ind=\\n,\n"
    "\tkbs=^?, kcub1=\\EOD, kcud1=\\EOB, kcuf1=\\EOC, kcuu1=\\EOA, kdch1=\\E[3~,\n"
    "\tkend=\\EOF, khome=\\EOH, knp=\\E[6~, kpp=\\E[5~, op=\\E[39;49m, rc=\\E8,\n"
    "\trev=\\E[7m, ri=\\EM, rmcup=\\E[?1049l, rmkx=\\E[?1l\\E>, rmso=\\E[27m,\n"
    "\trmul=\\E[24m, sc=\\E7, setab=\\E[4%p1%dm, setaf=\\E[3%p1%dm, sgr0=\\E[m,\n"
    "\tsitm=\\E[3m, ritm=\\E[23m, smcup=\\E[?1049h, smkx=\\E[?1h\\E=,\n"
    "\tsmso=\\E[7m, smul=\\E[4m,\n";

/* ---- parsing ---- */

/* Find the entry named `name` in the database text; return a pointer to
 * its first line and set *end to just past its last. */
static const char *find_entry(const char *db, const char *name, const char **end)
{
    size_t nl = strlen(name);
    const char *p = db;
    while (*p) {
        const char *line = p;
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        p = *eol ? eol + 1 : eol;
        if (*line == '#' || *line == ' ' || *line == '\t' || line == eol)
            continue;
        /* the names: up to the first unescaped comma; the last is a description */
        const char *comma = line;
        while (comma < eol && *comma != ',') comma++;
        int match = 0;
        const char *f = line;
        while (f < comma) {
            const char *bar = f;
            while (bar < comma && *bar != '|') bar++;
            if (bar < comma && (size_t)(bar - f) == nl && !strncmp(f, name, nl))
                match = 1;
            /* a lone name (no bar at all) is a name too */
            if (bar == comma && f == line && (size_t)(bar - f) == nl && !strncmp(f, name, nl))
                match = 1;
            f = bar + 1;
        }
        if (!match) continue;
        /* the entry runs to the next line that starts in the first column */
        const char *q = p;
        while (*q) {
            if (*q != ' ' && *q != '\t' && *q != '#' && *q != '\n')
                break;
            const char *e = strchr(q, '\n');
            q = e ? e + 1 : q + strlen(q);
        }
        *end = q;
        return line;
    }
    return NULL;
}

static struct cap *lookup(TERMINAL *t, const char *name)
{
    for (int i = 0; i < t->ncaps; i++)
        if (!strcmp(t->caps[i].name, name))
            return &t->caps[i];
    return NULL;
}

static int octal(const char **sp)
{
    int v = 0;
    for (int i = 0; i < 3 && **sp >= '0' && **sp <= '7'; i++)
        v = v * 8 + (*(*sp)++ - '0');
    return v;
}

/* Decode a string value, from s up to e. */
static char *decode(const char *s, const char *e)
{
    char *out = malloc(e - s + 1), *o = out;
    if (!out) return NULL;
    while (s < e) {
        char c = *s++;
        if (c == '\\' && s < e) {
            c = *s++;
            switch (c) {
            case 'E': case 'e': *o++ = 033; break;
            case 'n': case 'l': *o++ = '\n'; break;
            case 'r': *o++ = '\r'; break;
            case 't': *o++ = '\t'; break;
            case 'b': *o++ = '\b'; break;
            case 'f': *o++ = '\f'; break;
            case 's': *o++ = ' '; break;
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                s--;
                int v = octal(&s);
                *o++ = v ? (char)v : (char)0200;    /* a NUL stays visible */
                break;
            }
            default: *o++ = c; break;               /* \\ \, \^ \: */
            }
        } else if (c == '^' && s < e) {
            c = *s++;
            *o++ = c == '?' ? 0177 : (c & 037);
        } else {
            *o++ = c;
        }
    }
    *o = 0;
    return out;
}

/* Add the capabilities of entry `name` that t doesn't have yet. */
static int load_entry(TERMINAL *t, const char *db, const char *name, int depth)
{
    const char *end;
    const char *p = find_entry(db, name, &end);
    if (!p) return -1;
    if (depth > 8) return 0;
    /* skip the names */
    const char *names = p;
    while (p < end && *p != ',') p++;
    if (!t->names) {
        t->names = malloc(p - names + 1);
        if (t->names) {
            memcpy(t->names, names, p - names);
            t->names[p - names] = 0;
        }
    }
    if (p < end) p++;
    for (;;) {
        /* skip blanks, newlines and comment lines */
        for (;;) {
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n')) p++;
            if (p < end && *p == '#' && (p == db || p[-1] == '\n' || p[-1] == '\t' || p[-1] == ' ')) {
                const char *eol = memchr(p, '\n', end - p);
                p = eol ? eol + 1 : end;
                continue;
            }
            break;
        }
        if (p >= end) break;
        /* one field, up to an unescaped comma */
        const char *f = p;
        while (p < end && *p != ',') {
            if (*p == '\\' && p + 1 < end) p++;
            p++;
        }
        const char *fe = p;
        if (p < end) p++;
        const char *n = f;
        while (n < fe && (*n == '_' || (*n >= 'a' && *n <= 'z') ||
                          (*n >= 'A' && *n <= 'Z') || (*n >= '0' && *n <= '9')))
            n++;
        size_t len = n - f;
        if (len == 0 || len >= sizeof t->caps[0].name)
            continue;
        char cname[sizeof t->caps[0].name];
        memcpy(cname, f, len);
        cname[len] = 0;
        if (!strcmp(cname, "use") && n < fe && *n == '=') {
            char other[64];
            size_t ol = fe - n - 1;
            if (ol >= sizeof other) continue;
            memcpy(other, n + 1, ol);
            other[ol] = 0;
            load_entry(t, db, other, depth + 1);
            continue;
        }
        if (lookup(t, cname) || t->ncaps >= MAXCAPS)
            continue;
        struct cap *c = &t->caps[t->ncaps];
        memset(c, 0, sizeof *c);
        strcpy(c->name, cname);
        if (n < fe && *n == '=') {
            c->type = '=';
            c->str = decode(n + 1, fe);
            if (!c->str) continue;
        } else if (n < fe && *n == '#') {
            c->type = '#';
            c->num = (int)strtol(n + 1, NULL, 0);
        } else if (n < fe && *n == '@') {
            c->type = '@';
        } else {
            c->type = '!';
        }
        t->ncaps++;
    }
    return 0;
}

static char *read_db(void)
{
    const char *path = getenv("TERMINFO");
    if (!path || !*path) path = "/etc/terminfo";
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 16384, len = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (!buf) { close(fd); return NULL; }
        if (len + 4096 > cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) { free(buf); close(fd); return NULL; }
            buf = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, buf + len, cap - len - 1);
        if (r < 0) { free(buf); close(fd); return NULL; }
        if (r == 0) break;
        len += r;
    }
    close(fd);
    buf[len] = 0;
    return buf;
}

static void set_num(TERMINAL *t, const char *name, int v)
{
    struct cap *c = lookup(t, name);
    if (!c && t->ncaps < MAXCAPS) {
        c = &t->caps[t->ncaps++];
        memset(c, 0, sizeof *c);
        strcpy(c->name, name);
    }
    if (c) {
        c->type = '#';
        c->num = v;
    }
}

static void free_term(TERMINAL *t)
{
    if (!t) return;
    for (int i = 0; i < t->ncaps; i++)
        free(t->caps[i].str);
    free(t->names);
    free(t);
}

int setupterm(const char *term, int fd, int *errret)
{
    if (!term || !*term) term = getenv("TERM");
    if (!term || !*term) term = "dumb";
    TERMINAL *t = calloc(1, sizeof *t);
    if (!t) {
        if (errret) { *errret = -1; return ERR; }
        fprintf(stderr, "setupterm: out of memory\n");
        exit(1);
    }
    snprintf(t->term, sizeof t->term, "%s", term);
    char *db = read_db();
    int found;
    if (db) {
        found = load_entry(t, db, term, 0) == 0;
        free(db);
    } else {
        found = load_entry(t, builtin, strcmp(term, "dumb") ? "ansi-builtin" : "dumb", 0) == 0;
    }
    if (!found) {
        free_term(t);
        if (errret) {
            *errret = 0;
            return ERR;
        }
        fprintf(stderr, "'%s': unknown terminal type.\n", term);
        exit(1);
    }

    /* the real size: the window's, else $LINES and $COLUMNS, else the entry's */
    struct winsize ws;
    if (fd >= 0 && ioctl(fd, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row) set_num(t, "lines", ws.ws_row);
        if (ws.ws_col) set_num(t, "cols", ws.ws_col);
    }
    const char *e;
    if ((e = getenv("LINES")) && atoi(e) > 0) set_num(t, "lines", atoi(e));
    if ((e = getenv("COLUMNS")) && atoi(e) > 0) set_num(t, "cols", atoi(e));

    if (cur_term) del_curterm(cur_term);
    cur_term = t;
    snprintf(ttytype, sizeof ttytype, "%s", t->names ? t->names : term);
    char *pc = tigetstr("pad");
    PC = pc ? *pc : 0;
    BC = tigetstr("cub1");
    UP = tigetstr("cuu1");
    if (errret) *errret = 1;
    return OK;
}

int restartterm(const char *term, int fd, int *errret)
{
    return setupterm(term, fd, errret);
}

TERMINAL *set_curterm(TERMINAL *t)
{
    TERMINAL *old = cur_term;
    cur_term = t;
    return old;
}

int del_curterm(TERMINAL *t)
{
    if (!t) return ERR;
    if (t == cur_term) cur_term = NULL;
    free_term(t);
    return OK;
}

const char *termname(void)
{
    return cur_term ? cur_term->term : "";
}

const char *longname(void)
{
    const char *bar = strrchr(ttytype, '|');
    return bar ? bar + 1 : ttytype;
}

int tigetflag(const char *cap)
{
    struct cap *c = cur_term ? lookup(cur_term, cap) : NULL;
    return c && c->type == '!';
}

int tigetnum(const char *cap)
{
    struct cap *c = cur_term ? lookup(cur_term, cap) : NULL;
    return c && c->type == '#' ? c->num : -1;
}

char *tigetstr(const char *cap)
{
    struct cap *c = cur_term ? lookup(cur_term, cap) : NULL;
    return c && c->type == '=' ? c->str : NULL;
}

/* ---- tparm: the parameter language ---- */

static char tparm_buf[1024];

static char *tparm_v(const char *s, long *params)
{
    static long dyn[26], stat_[26];   /* %P[a-z] per call, %P[A-Z] kept */
    long stack[32];
    int sp = 0;
    char *o = tparm_buf, *oe = tparm_buf + sizeof tparm_buf - 1;
    long p[9];
    memcpy(p, params, sizeof p);
    memset(dyn, 0, sizeof dyn);
#define PUSH(v) do { if (sp < 32) stack[sp++] = (v); } while (0)
#define POP()   (sp > 0 ? stack[--sp] : 0)
#define OUT(c)  do { if (o < oe) *o++ = (c); } while (0)
    if (!s) return NULL;
    while (*s) {
        if (*s != '%') {
            OUT(*s++);
            continue;
        }
        s++;
        char c = *s++;
        switch (c) {
        case '%': OUT('%'); break;
        case 'c': OUT((char)POP()); break;
        case 'p':
            if (*s >= '1' && *s <= '9') PUSH(p[*s - '1']);
            if (*s) s++;
            break;
        case 'P':
            if (*s >= 'a' && *s <= 'z') dyn[*s - 'a'] = POP();
            else if (*s >= 'A' && *s <= 'Z') stat_[*s - 'A'] = POP();
            if (*s) s++;
            break;
        case 'g':
            if (*s >= 'a' && *s <= 'z') PUSH(dyn[*s - 'a']);
            else if (*s >= 'A' && *s <= 'Z') PUSH(stat_[*s - 'A']);
            if (*s) s++;
            break;
        case '\'':
            PUSH((unsigned char)*s);
            if (*s) s++;
            if (*s == '\'') s++;
            break;
        case '{': {
            long v = strtol(s, (char **)&s, 10);
            if (*s == '}') s++;
            PUSH(v);
            break;
        }
        case 'l': {
            const char *str = (const char *)POP();
            PUSH(str ? (long)strlen(str) : 0);
            break;
        }
        case '+': { long b = POP(), a = POP(); PUSH(a + b); break; }
        case '-': { long b = POP(), a = POP(); PUSH(a - b); break; }
        case '*': { long b = POP(), a = POP(); PUSH(a * b); break; }
        case '/': { long b = POP(), a = POP(); PUSH(b ? a / b : 0); break; }
        case 'm': { long b = POP(), a = POP(); PUSH(b ? a % b : 0); break; }
        case '&': { long b = POP(), a = POP(); PUSH(a & b); break; }
        case '|': { long b = POP(), a = POP(); PUSH(a | b); break; }
        case '^': { long b = POP(), a = POP(); PUSH(a ^ b); break; }
        case '=': { long b = POP(), a = POP(); PUSH(a == b); break; }
        case '>': { long b = POP(), a = POP(); PUSH(a > b); break; }
        case '<': { long b = POP(), a = POP(); PUSH(a < b); break; }
        case 'A': { long b = POP(), a = POP(); PUSH(a && b); break; }
        case 'O': { long b = POP(), a = POP(); PUSH(a || b); break; }
        case '!': { long a = POP(); PUSH(!a); break; }
        case '~': { long a = POP(); PUSH(~a); break; }
        case 'i': p[0]++; p[1]++; break;
        case '?': break;
        case 't':
            if (!POP()) {
                /* skip to the matching %e or %; at this level */
                int level = 0;
                while (*s) {
                    if (*s == '%' && s[1]) {
                        char d = s[1];
                        s += 2;
                        if (d == '?') level++;
                        else if (d == ';') { if (level-- == 0) break; }
                        else if (d == 'e' && level == 0) break;
                    } else {
                        s++;
                    }
                }
            }
            break;
        case 'e': {
            /* the then-part ran: skip to the matching %; */
            int level = 0;
            while (*s) {
                if (*s == '%' && s[1]) {
                    char d = s[1];
                    s += 2;
                    if (d == '?') level++;
                    else if (d == ';') { if (level-- == 0) break; }
                } else {
                    s++;
                }
            }
            break;
        }
        case ';': break;
        default: {
            /* %[[:]flags][width[.precision]][doxXs] */
            char fmt[24], *f = fmt;
            *f++ = '%';
            s--;
            if (*s == ':') s++;
            while (*s && strchr("-+# ", *s) && f < fmt + 8) *f++ = *s++;
            while (*s && ((*s >= '0' && *s <= '9') || *s == '.') && f < fmt + 18) *f++ = *s++;
            char conv = *s ? *s++ : 'd';
            if (!strchr("doxXs", conv)) break;
            char tmp[256];
            if (conv == 's') {
                *f++ = 's';
                *f = 0;
                const char *str = (const char *)POP();
                snprintf(tmp, sizeof tmp, fmt, str ? str : "");
            } else {
                *f++ = 'l';
                *f++ = conv;
                *f = 0;
                snprintf(tmp, sizeof tmp, fmt, POP());
            }
            for (char *q = tmp; *q; q++) OUT(*q);
            break;
        }
        }
    }
    *o = 0;
    return tparm_buf;
#undef PUSH
#undef POP
#undef OUT
}

char *tparm(const char *str, ...)
{
    long p[9];
    va_list ap;
    va_start(ap, str);
    for (int i = 0; i < 9; i++) p[i] = va_arg(ap, long);
    va_end(ap);
    return tparm_v(str, p);
}

char *tiparm(const char *str, ...)
{
    long p[9];
    va_list ap;
    va_start(ap, str);
    for (int i = 0; i < 9; i++) p[i] = va_arg(ap, long);
    va_end(ap);
    return tparm_v(str, p);
}

int tputs(const char *str, int affcnt, int (*out)(int))
{
    (void)affcnt;
    if (!str) return ERR;
    while (*str) {
        if (str[0] == '$' && str[1] == '<') {
            const char *e = strchr(str, '>');
            if (e) {
                str = e + 1;
                continue;
            }
        }
        out((unsigned char)*str == 0200 ? 0 : (unsigned char)*str);
        str++;
    }
    return OK;
}

int putp(const char *str)
{
    return tputs(str, 1, putchar);
}

/* ---- termcap ---- */

static const char capmap[][2][8] = {
    {"am", "am"}, {"bw", "bw"}, {"km", "km"}, {"mi", "mir"}, {"ms", "msgr"},
    {"xn", "xenl"}, {"ut", "bce"}, {"xo", "xon"}, {"eo", "eo"}, {"hc", "hc"},
    {"co", "cols"}, {"li", "lines"}, {"Co", "colors"}, {"pa", "pairs"},
    {"it", "it"}, {"sg", "xmc"},
    {"cm", "cup"}, {"cl", "clear"}, {"ce", "el"}, {"cb", "el1"}, {"cd", "ed"},
    {"ho", "home"}, {"cr", "cr"}, {"bl", "bel"}, {"vb", "flash"},
    {"up", "cuu1"}, {"do", "cud1"}, {"le", "cub1"}, {"nd", "cuf1"},
    {"UP", "cuu"}, {"DO", "cud"}, {"LE", "cub"}, {"RI", "cuf"},
    {"ch", "hpa"}, {"cv", "vpa"}, {"cs", "csr"}, {"sf", "ind"}, {"sr", "ri"},
    {"SF", "indn"}, {"SR", "rin"}, {"al", "il1"}, {"dl", "dl1"},
    {"AL", "il"}, {"DL", "dl"}, {"ic", "ich1"}, {"dc", "dch1"},
    {"IC", "ich"}, {"DC", "dch"}, {"ec", "ech"}, {"im", "smir"}, {"ei", "rmir"},
    {"ta", "ht"}, {"bt", "cbt"}, {"st", "hts"}, {"ct", "tbc"},
    {"sc", "sc"}, {"rc", "rc"},
    {"so", "smso"}, {"se", "rmso"}, {"us", "smul"}, {"ue", "rmul"},
    {"md", "bold"}, {"mh", "dim"}, {"mr", "rev"}, {"mb", "blink"},
    {"mk", "invis"}, {"me", "sgr0"}, {"ZH", "sitm"}, {"ZR", "ritm"},
    {"as", "smacs"}, {"ae", "rmacs"}, {"ac", "acsc"}, {"eA", "enacs"},
    {"vi", "civis"}, {"ve", "cnorm"}, {"vs", "cvvis"},
    {"ti", "smcup"}, {"te", "rmcup"}, {"ks", "smkx"}, {"ke", "rmkx"},
    {"is", "is2"}, {"r1", "rs1"}, {"r2", "rs2"}, {"AF", "setaf"},
    {"AB", "setab"}, {"op", "op"}, {"pc", "pad"},
    {"ku", "kcuu1"}, {"kd", "kcud1"}, {"kl", "kcub1"}, {"kr", "kcuf1"},
    {"kb", "kbs"}, {"kh", "khome"}, {"@7", "kend"}, {"kN", "knp"},
    {"kP", "kpp"}, {"kD", "kdch1"}, {"kI", "kich1"}, {"kB", "kcbt"},
    {"k1", "kf1"}, {"k2", "kf2"}, {"k3", "kf3"}, {"k4", "kf4"},
    {"k5", "kf5"}, {"k6", "kf6"}, {"k7", "kf7"}, {"k8", "kf8"},
    {"k9", "kf9"}, {"k;", "kf10"}, {"F1", "kf11"}, {"F2", "kf12"},
};

static const char *tc_name(const char *id)
{
    for (size_t i = 0; i < sizeof capmap / sizeof capmap[0]; i++)
        if (!strcmp(capmap[i][0], id))
            return capmap[i][1];
    return id;
}

int tgetent(char *bp, const char *name)
{
    (void)bp;
    int err;
    if (setupterm(name, 1, &err) == OK)
        return 1;
    return err;
}

int tgetflag(const char *id)
{
    return tigetflag(tc_name(id));
}

int tgetnum(const char *id)
{
    return tigetnum(tc_name(id));
}

char *tgetstr(const char *id, char **area)
{
    char *s = tigetstr(tc_name(id));
    if (!s || !area || !*area)
        return s;
    char *r = *area;
    strcpy(r, s);
    *area += strlen(s) + 1;
    return r;
}

char *tgoto(const char *cap, int col, int row)
{
    return tparm(cap, (long)row, (long)col);
}
