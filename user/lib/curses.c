/*
 * curses (curses.h), on terminfo (term.h).
 *
 * Windows have cells of their own (subwindows point into their parent's).
 * wnoutrefresh copies a window into newscr, the screen as it should look;
 * doupdate compares newscr with curscr, what the terminal shows, and sends
 * the difference (cup, attribute changes, UTF-8 characters) in one write.
 * Every capability comes from the terminal's entry. Keys are decoded with
 * the entry's key strings first, then the usual ANSI/xterm sequences.
 */
#include <curses.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <term.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

WINDOW *stdscr, *curscr;
int LINES, COLS, COLORS, COLOR_PAIRS, TABSIZE = 8, ESCDELAY = 300;
chtype acs_map[20];

typedef curses_cell cell;

static cell *newscr, *cur;              /* what should show; what does */
static int rows, cols;
static int active;                      /* between initscr and endwin */
static int started;                     /* initscr has run */
static int full_redraw;
static int cursor_vis = 1;
static int colors_on;
static short pair_fg[256], pair_bg[256];
static struct termios shell_tio, prog_tio, saved_tty;
static int in_fd = 0, out_fd = 1;
static int pushed[8], npushed;          /* ungetch */
static int new_y, new_x;                /* where the cursor should be */
static int do_echo = 1;
static int keypad_xmit;                 /* smkx sent */
static volatile sig_atomic_t got_winch;

static cell *at(WINDOW *w, int y, int x);

/* the capabilities, looked up once */
static char *c_cup, *c_clear, *c_el, *c_ed, *c_smcup, *c_rmcup, *c_civis, *c_cnorm,
    *c_cvvis, *c_sgr0, *c_bold, *c_dim, *c_smul, *c_rev, *c_blink, *c_sitm, *c_invis,
    *c_setaf, *c_setab, *c_op, *c_smkx, *c_rmkx, *c_bel, *c_flash, *c_home;
static int f_am, f_xenl, f_bce;

/* ---- output ---- */

static char obuf[16384];
static int olen;

static void oflush(void)
{
    for (int done = 0; done < olen;) {
        long n = write(out_fd, obuf + done, olen - done);
        if (n <= 0)
            break;
        done += n;
    }
    olen = 0;
}

static void oput(const char *s, int n)
{
    if (olen + n > (int)sizeof(obuf))
        oflush();
    if (n > (int)sizeof(obuf))
        n = sizeof(obuf);
    memcpy(obuf + olen, s, n);
    olen += n;
}

static int oputc(int c)
{
    char ch = (char)c;
    oput(&ch, 1);
    return c;
}

/* Send a capability (padding dropped); nothing if the terminal lacks it. */
static void cap(const char *s)
{
    if (s)
        tputs(s, 1, oputc);
}

static void goto_yx(int y, int x)
{
    cap(tparm(c_cup, (long)y, (long)x));
}

static void put_utf8(unsigned c)
{
    char b[4];
    int n;
    if (c < 0x80) {
        b[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        b[0] = (char)(0xc0 | c >> 6);
        b[1] = (char)(0x80 | (c & 0x3f));
        n = 2;
    } else if (c < 0x10000) {
        b[0] = (char)(0xe0 | c >> 12);
        b[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        b[2] = (char)(0x80 | (c & 0x3f));
        n = 3;
    } else {
        b[0] = (char)(0xf0 | c >> 18);
        b[1] = (char)(0x80 | ((c >> 12) & 0x3f));
        b[2] = (char)(0x80 | ((c >> 6) & 0x3f));
        b[3] = (char)(0x80 | (c & 0x3f));
        n = 4;
    }
    oput(b, n);
}

/* Colors past what the terminal has: the bright ones as bold dark ones. */
static int fit_color(int c, attr_t *a)
{
    if (c < 0 || c < COLORS)
        return c;
    if (COLORS == 8 && c < 16) {
        if (a)
            *a |= A_BOLD;
        return c - 8;
    }
    return COLORS > 0 ? c % COLORS : -1;
}

static void sgr(attr_t a)
{
    cap(c_sgr0);
    int p = PAIR_NUMBER(a);
    short fg = -1, bg = -1;
    if (colors_on) {
        fg = pair_fg[p];
        bg = pair_bg[p];
        fg = (short)fit_color(fg, &a);
        bg = (short)fit_color(bg, NULL);
    }
    if (a & A_BOLD) cap(c_bold);
    if (a & A_DIM) cap(c_dim);
    if (a & A_ITALIC) cap(c_sitm);
    if (a & A_UNDERLINE) cap(c_smul);
    if (a & A_BLINK) cap(c_blink);
    if (a & A_REVERSE) cap(c_rev);
    if (a & A_INVIS) cap(c_invis);
    if (fg >= 0 && c_setaf) cap(tparm(c_setaf, (long)fg));
    if (bg >= 0 && c_setab) cap(tparm(c_setab, (long)bg));
}

/* ---- terminal modes and size ---- */

static void set_tio(void)
{
    tcsetattr(in_fd, TCSANOW, &prog_tio);
}

static void measure(int *r, int *c)
{
    struct winsize ws;
    int lr = tigetnum("lines"), lc = tigetnum("cols");
    *r = lr > 1 ? lr : 24;
    *c = lc > 1 ? lc : 80;
    if (ioctl(out_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 1 && ws.ws_col > 1) {
        *r = ws.ws_row;
        *c = ws.ws_col;
    }
    const char *e = getenv("LINES");
    if (e && atoi(e) > 1)
        *r = atoi(e);
    e = getenv("COLUMNS");
    if (e && atoi(e) > 1)
        *c = atoi(e);
    if (*r > 500)
        *r = 500;
    if (*c > 1000)
        *c = 1000;
}

static void blank(cell *c, int n, attr_t a)
{
    for (int i = 0; i < n; i++) {
        c[i].ch = ' ';
        c[i].attr = a;
    }
}

static int alloc_screens(int r, int c)
{
    cell *n = malloc(sizeof(cell) * (size_t)r * c);
    cell *p = malloc(sizeof(cell) * (size_t)r * c);
    if (!n || !p) {
        free(n);
        free(p);
        return ERR;
    }
    free(newscr);
    free(cur);
    newscr = n;
    cur = p;
    rows = r;
    cols = c;
    blank(newscr, r * c, A_NORMAL);
    blank(cur, r * c, A_NORMAL);
    LINES = r;
    COLS = c;
    if (curscr) {
        curscr->rows = r;
        curscr->cols = c;
        curscr->cells = cur;
        curscr->stride = c;
    }
    full_redraw = 1;
    return OK;
}

static void enter_screen(void)
{
    cap(c_smcup);                       /* the alternate screen keeps the shell's text */
    if (keypad_xmit)
        cap(c_smkx);
    cap(c_sgr0);
    cap(c_clear);
    if (!cursor_vis)
        cap(c_civis);
    oflush();
    full_redraw = 1;
}

static void leave_screen(void)
{
    cap(c_sgr0);
    goto_yx(rows - 1, 0);
    cap(c_cnorm);
    if (keypad_xmit)
        cap(c_rmkx);
    cap(c_rmcup);
    oflush();
}

static void on_tstp(int sig);

static void on_cont(int sig)
{
    (void)sig;
    signal(SIGTSTP, on_tstp);
    set_tio();
    enter_screen();
    got_winch = 1;                      /* the size may have changed meanwhile */
    if (npushed < 8)
        pushed[npushed++] = KEY_RESIZE; /* the program draws everything again */
}

static void on_tstp(int sig)
{
    (void)sig;
    leave_screen();
    tcsetattr(in_fd, TCSANOW, &shell_tio);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGCONT, on_cont);
    raise(SIGTSTP);
}

static void on_winch(int sig)
{
    (void)sig;
    got_winch = 1;
}

static void at_exit(void)
{
    if (active)
        endwin();
}

static void catch_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_winch;           /* no SA_RESTART: a waiting getch wakes */
    sigaction(SIGWINCH, &sa, NULL);
    signal(SIGTSTP, on_tstp);
}

static void look_up_caps(void)
{
    c_cup = tigetstr("cup");
    c_clear = tigetstr("clear");
    c_el = tigetstr("el");
    c_ed = tigetstr("ed");
    c_home = tigetstr("home");
    c_smcup = tigetstr("smcup");
    c_rmcup = tigetstr("rmcup");
    c_civis = tigetstr("civis");
    c_cnorm = tigetstr("cnorm");
    c_cvvis = tigetstr("cvvis");
    c_sgr0 = tigetstr("sgr0");
    c_bold = tigetstr("bold");
    c_dim = tigetstr("dim");
    c_smul = tigetstr("smul");
    c_rev = tigetstr("rev");
    c_blink = tigetstr("blink");
    c_sitm = tigetstr("sitm");
    c_invis = tigetstr("invis");
    c_setaf = tigetstr("setaf");
    c_setab = tigetstr("setab");
    c_op = tigetstr("op");
    c_smkx = tigetstr("smkx");
    c_rmkx = tigetstr("rmkx");
    c_bel = tigetstr("bel");
    c_flash = tigetstr("flash");
    f_am = tigetflag("am");
    f_xenl = tigetflag("xenl");
    f_bce = tigetflag("bce");
    if (!c_rev && tigetstr("smso"))
        c_rev = tigetstr("smso");
    if (!c_clear && c_cup) {
        static char clr[64];
        snprintf(clr, sizeof clr, "%s%s", tparm(c_cup, 0L, 0L), c_ed ? c_ed : "");
        c_clear = clr;
    }
    int n = tigetnum("colors");
    COLORS = n > 0 && c_setaf ? (n > 256 ? 256 : n) : 0;
    COLOR_PAIRS = COLORS ? 256 : 0;
}

static WINDOW *make_win(int r, int c, int y, int x)
{
    if (r <= 0 || c <= 0)
        return NULL;
    WINDOW *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->cells = malloc(sizeof(cell) * (size_t)r * c);
    if (!w->cells) {
        free(w);
        return NULL;
    }
    w->dirty = malloc((size_t)r);
    if (!w->dirty) {
        free(w->cells);
        free(w);
        return NULL;
    }
    memset(w->dirty, 1, (size_t)r);
    blank(w->cells, r * c, A_NORMAL);
    w->y0 = y;
    w->x0 = x;
    w->rows = r;
    w->cols = c;
    w->stride = c;
    w->bot = r - 1;
    w->delay_ms = -1;
    return w;
}

WINDOW *initscr(void)
{
    if (active)
        return stdscr;
    if (!isatty(in_fd)) {
        fprintf(stderr, "curses: standard input is not a terminal\n");
        exit(1);
    }
    if (!started) {
        int err;
        if (setupterm(NULL, out_fd, &err) != OK) {
            const char *t = getenv("TERM");
            fprintf(stderr, err < 0 ? "curses: no terminal database (/etc/terminfo)\n"
                                    : "curses: unknown terminal type '%s'\n", t ? t : "");
            exit(1);
        }
        look_up_caps();
        const char *ed = getenv("ESCDELAY");
        if (ed && atoi(ed) > 0)
            ESCDELAY = atoi(ed);
        if (!c_cup) {
            fprintf(stderr, "curses: terminal type '%s' cannot address the cursor\n", termname());
            exit(1);
        }
        tcgetattr(in_fd, &shell_tio);
        prog_tio = shell_tio;
        prog_tio.c_lflag &= ~ECHO;      /* curses echoes for itself */
        saved_tty = prog_tio;
        const char *ascii = getenv("CURSES_ASCII");
        static const unsigned uni[] = { 0x2500, 0x2502, 0x250c, 0x2510, 0x2514, 0x2518, 0x251c,
                                        0x2524, 0x252c, 0x2534, 0x253c, 0x2588, 0x2592, 0x00b7,
                                        0x25c6, 0x00b0, 0x2191, 0x2193, 0x2190, 0x2192 };
        static const char asc[] = "-|+++++++++#:o+'^v<>";
        for (int i = 0; i < 20; i++)
            acs_map[i] = ascii ? (chtype)(unsigned char)asc[i] : uni[i];
        int r, c;
        measure(&r, &c);
        curscr = calloc(1, sizeof(*curscr));
        if (!curscr || alloc_screens(r, c) != OK)
            return NULL;
        stdscr = make_win(r, c, 0, 0);
        if (!stdscr)
            return NULL;
        started = 1;
    }
    set_tio();
    active = 1;
    enter_screen();
    catch_signals();
    static int registered;
    if (!registered++)
        atexit(at_exit);
    return stdscr;
}

int endwin(void)
{
    if (!active)
        return ERR;
    leave_screen();
    tcsetattr(in_fd, TCSAFLUSH, &shell_tio);  /* (keys typed for us go too) */
    signal(SIGTSTP, SIG_DFL);
    active = 0;
    return OK;
}

bool isendwin(void) { return started && !active; }

int baudrate(void) { return (int)115200; }
char erasechar(void) { return (char)shell_tio.c_cc[VERASE]; }
char killchar(void) { return (char)shell_tio.c_cc[VKILL]; }
bool has_ic(void) { return tigetstr("ich1") || tigetstr("ich") || tigetstr("smir"); }
bool has_il(void) { return tigetstr("il1") || tigetstr("il") || tigetstr("csr"); }

/* ---- windows ---- */

WINDOW *newwin(int r, int c, int y, int x)
{
    if (r == 0) r = LINES - y;
    if (c == 0) c = COLS - x;
    return make_win(r, c, y, x);
}

WINDOW *derwin(WINDOW *o, int r, int c, int y, int x)
{
    if (!o || y < 0 || x < 0)
        return NULL;
    if (r == 0) r = o->rows - y;
    if (c == 0) c = o->cols - x;
    if (r <= 0 || c <= 0 || y + r > o->rows || x + c > o->cols)
        return NULL;
    WINDOW *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->dirty = malloc((size_t)r);
    if (!w->dirty) {
        free(w);
        return NULL;
    }
    memset(w->dirty, 1, (size_t)r);
    w->parent = o;
    w->py = y;
    w->px = x;
    w->y0 = o->y0 + y;
    w->x0 = o->x0 + x;
    w->rows = r;
    w->cols = c;
    w->cells = o->cells + y * o->stride + x;
    w->stride = o->stride;
    w->bot = r - 1;
    w->attrs = o->attrs;
    w->bkgd = o->bkgd;
    w->delay_ms = -1;
    o->nsubs++;
    return w;
}

WINDOW *subwin(WINDOW *o, int r, int c, int y, int x)
{
    return o ? derwin(o, r, c, y - o->y0, x - o->x0) : NULL;
}

WINDOW *dupwin(WINDOW *o)
{
    if (!o)
        return NULL;
    WINDOW *w = make_win(o->rows, o->cols, o->y0, o->x0);
    if (!w)
        return NULL;
    cell *keep = w->cells;
    unsigned char *kd = w->dirty;
    *w = *o;
    w->cells = keep;
    w->dirty = kd;
    w->stride = o->cols;
    w->parent = NULL;
    w->nsubs = 0;
    for (int y = 0; y < o->rows; y++)
        memcpy(w->cells + y * w->stride, o->cells + y * o->stride, sizeof(cell) * o->cols);
    return w;
}

int delwin(WINDOW *w)
{
    if (!w || w->nsubs)
        return ERR;                     /* (its subwindows go first) */
    if (w->parent)
        w->parent->nsubs--;
    else
        free(w->cells);
    free(w->dirty);
    if (w == stdscr)
        stdscr = NULL;
    free(w);
    return OK;
}

int mvwin(WINDOW *w, int y, int x)
{
    if (!w || y < 0 || x < 0 || y + w->rows > LINES || x + w->cols > COLS)
        return ERR;
    w->y0 = y;
    w->x0 = x;
    touchwin(w);
    return OK;
}

int mvderwin(WINDOW *w, int y, int x)
{
    WINDOW *o = w ? w->parent : NULL;
    if (!o || y < 0 || x < 0 || y + w->rows > o->rows || x + w->cols > o->cols)
        return ERR;
    w->py = y;
    w->px = x;
    w->cells = o->cells + y * o->stride + x;
    return OK;
}

int wresize(WINDOW *w, int r, int c)
{
    if (!w || r <= 0 || c <= 0 || w->parent || w->nsubs)
        return ERR;
    cell *n = malloc(sizeof(cell) * (size_t)r * c);
    unsigned char *d = malloc((size_t)r);
    if (!n || !d) {
        free(n);
        free(d);
        return ERR;
    }
    memset(d, 1, (size_t)r);
    free(w->dirty);
    w->dirty = d;
    blank(n, r * c, w->bkgd);
    for (int y = 0; y < r && y < w->rows; y++)
        memcpy(n + y * c, w->cells + y * w->stride, sizeof(cell) * (c < w->cols ? c : w->cols));
    free(w->cells);
    w->cells = n;
    w->stride = c;
    w->rows = r;
    w->cols = c;
    if (w->cy >= r) w->cy = r - 1;
    if (w->cx >= c) w->cx = c - 1;
    w->top = 0;
    w->bot = r - 1;
    return OK;
}

void wsyncup(WINDOW *w) { (void)w; }
void wsyncdown(WINDOW *w) { (void)w; }
int syncok(WINDOW *w, bool on) { w->sync = on; return OK; }

static int copy_win(const WINDOW *s, WINDOW *d, int skip_blanks)
{
    if (!s || !d)
        return ERR;
    for (int y = 0; y < s->rows; y++) {
        int dy = s->y0 + y - d->y0;
        if (dy < 0 || dy >= d->rows)
            continue;
        for (int x = 0; x < s->cols; x++) {
            int dx = s->x0 + x - d->x0;
            if (dx < 0 || dx >= d->cols)
                continue;
            cell c = s->cells[y * s->stride + x];
            if (skip_blanks && c.ch == ' ')
                continue;
            *at(d, dy, dx) = c;
        }
    }
    return OK;
}

int overlay(const WINDOW *s, WINDOW *d) { return copy_win(s, d, 1); }
int overwrite(const WINDOW *s, WINDOW *d) { return copy_win(s, d, 0); }

/* The terminal changed size: the screens and stdscr follow. */
int resize_term(int r, int c)
{
    if (r < 2 || c < 2 || !started)
        return ERR;
    if (r == rows && c == cols)
        return OK;
    if (alloc_screens(r, c) != OK)
        return ERR;
    if (stdscr && !stdscr->nsubs)
        wresize(stdscr, r, c);
    return OK;
}

int resizeterm(int r, int c)
{
    int ret = resize_term(r, c);
    if (ret == OK && npushed < 8)
        pushed[npushed++] = KEY_RESIZE;
    return ret;
}

bool is_term_resized(int r, int c) { return r != rows || c != cols; }

/* ---- modes ---- */

int cbreak(void) { prog_tio.c_lflag &= ~ICANON; prog_tio.c_lflag |= ISIG; prog_tio.c_cc[VMIN] = 1;
                   prog_tio.c_cc[VTIME] = 0; set_tio(); return OK; }
int nocbreak(void) { prog_tio.c_lflag |= ICANON; set_tio(); return OK; }
int raw(void) { prog_tio.c_lflag &= ~(ICANON | ISIG | IEXTEN); prog_tio.c_iflag &= ~(IXON | ICRNL);
                prog_tio.c_cc[VMIN] = 1; prog_tio.c_cc[VTIME] = 0; set_tio(); return OK; }
int noraw(void) { prog_tio.c_lflag |= ICANON | ISIG | IEXTEN; prog_tio.c_iflag |= IXON | ICRNL;
                  set_tio(); return OK; }
int echo(void) { do_echo = 1; return OK; }
int noecho(void) { do_echo = 0; return OK; }
int nl(void) { prog_tio.c_iflag |= ICRNL; prog_tio.c_oflag |= ONLCR; set_tio(); return OK; }
int nonl(void) { prog_tio.c_iflag &= ~ICRNL; prog_tio.c_oflag &= ~ONLCR; set_tio(); return OK; }

int halfdelay(int tenths)
{
    if (tenths < 1 || tenths > 255)
        return ERR;
    cbreak();
    if (stdscr)
        stdscr->delay_ms = tenths * 100;
    return OK;
}

int keypad(WINDOW *w, bool on)
{
    w->keypad = on;
    if (on && !keypad_xmit) {
        keypad_xmit = 1;
        if (active) {
            cap(c_smkx);
            oflush();
        }
    }
    return OK;
}

int nodelay(WINDOW *w, bool on) { w->delay_ms = on ? 0 : -1; return OK; }
void wtimeout(WINDOW *w, int ms) { w->delay_ms = ms; }
void timeout(int ms) { wtimeout(stdscr, ms); }
int notimeout(WINDOW *w, bool on) { (void)w; (void)on; return OK; }
int intrflush(WINDOW *w, bool on) { (void)w; (void)on; return OK; }
int meta(WINDOW *w, bool on) { (void)w; (void)on; return OK; }
int idlok(WINDOW *w, bool on) { (void)w; (void)on; return OK; }
void idcok(WINDOW *w, bool on) { (void)w; (void)on; }
int leaveok(WINDOW *w, bool on) { w->leave = on; return OK; }
void immedok(WINDOW *w, bool on) { (void)w; (void)on; }
int scrollok(WINDOW *w, bool on) { w->scroll = on; return OK; }
int clearok(WINDOW *w, bool on) { w->clear = on; return OK; }
int typeahead(int fd) { (void)fd; return OK; }
int def_prog_mode(void) { tcgetattr(in_fd, &prog_tio); return OK; }
int def_shell_mode(void) { tcgetattr(in_fd, &shell_tio); return OK; }
int reset_prog_mode(void) { set_tio(); return OK; }
int reset_shell_mode(void) { return tcsetattr(in_fd, TCSANOW, &shell_tio) == 0 ? OK : ERR; }
int savetty(void) { saved_tty = prog_tio; return OK; }
int resetty(void) { prog_tio = saved_tty; set_tio(); return OK; }

int curs_set(int v)
{
    int old = cursor_vis;
    if (v < 0 || v > 2)
        return ERR;
    char *s = v == 0 ? c_civis : v == 2 && c_cvvis ? c_cvvis : c_cnorm;
    if (!s && v != 1)
        return ERR;
    cursor_vis = v;
    if (active) {
        cap(s);
        oflush();
    }
    return old;
}

int napms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, 0);
    return OK;
}

int beep(void) { cap(c_bel ? c_bel : c_flash); oflush(); return OK; }
int flash(void) { cap(c_flash ? c_flash : c_bel); oflush(); return OK; }

int flushinp(void)
{
    tcflush(in_fd, TCIFLUSH);
    npushed = 0;
    return OK;
}

/* ---- colors ---- */

int start_color(void)
{
    if (!COLORS)
        return ERR;
    colors_on = 1;
    pair_fg[0] = pair_bg[0] = -1;
    return OK;
}

bool has_colors(void)
{
    if (!started) {
        int err;
        if (setupterm(NULL, out_fd, &err) != OK)
            return false;
        int n = tigetnum("colors");
        return n > 0 && tigetstr("setaf");
    }
    return COLORS > 0;
}

bool can_change_color(void) { return false; }
int use_default_colors(void) { return OK; }

int assume_default_colors(int fg, int bg)
{
    pair_fg[0] = (short)fg;
    pair_bg[0] = (short)bg;
    full_redraw = 1;
    return OK;
}

int init_pair(short p, short fg, short bg)
{
    if (p < 1 || p >= 256 || fg < -1 || bg < -1 || fg >= 256 || bg >= 256)
        return ERR;
    pair_fg[p] = fg;
    pair_bg[p] = bg;
    full_redraw = 1;                    /* cells with this pair may look different now */
    return OK;
}

int pair_content(short p, short *fg, short *bg)
{
    if (p < 0 || p >= 256)
        return ERR;
    *fg = pair_fg[p];
    *bg = pair_bg[p];
    return OK;
}

int init_color(short c, short r, short g, short b) { (void)c; (void)r; (void)g; (void)b; return ERR; }

int color_content(short c, short *r, short *g, short *b)
{
    static const short base[8][3] = {
        {0, 0, 0}, {680, 0, 0}, {0, 680, 0}, {680, 680, 0},
        {0, 0, 680}, {680, 0, 680}, {0, 680, 680}, {680, 680, 680},
    };
    if (c < 0 || c >= (COLORS ? COLORS : 8))
        return ERR;
    int i = c & 7, hi = c >= 8 && c < 16;
    *r = base[i][0] ? (hi ? 1000 : base[i][0]) : (hi ? 330 : 0);
    *g = base[i][1] ? (hi ? 1000 : base[i][1]) : (hi ? 330 : 0);
    *b = base[i][2] ? (hi ? 1000 : base[i][2]) : (hi ? 330 : 0);
    return OK;
}

/* ---- drawing into windows ---- */

/* A cell, to be read or written: its line (and the parents' line) counts
   as changed. */
static cell *at(WINDOW *w, int y, int x)
{
    if (y < 0 || x < 0 || y >= w->rows || x >= w->cols)
        return NULL;
    w->dirty[y] = 1;
    int py = y;
    for (WINDOW *c = w; c->parent; c = c->parent) {
        py += c->py;
        c->parent->dirty[py] = 1;
    }
    return &w->cells[y * w->stride + x];
}

static attr_t blank_attr(WINDOW *w)
{
    return w->bkgd;
}

int wmove(WINDOW *w, int y, int x)
{
    if (!w || y < 0 || x < 0 || y >= w->rows || x >= w->cols)
        return ERR;
    w->cy = y;
    w->cx = x;
    return OK;
}

int move(int y, int x) { return wmove(stdscr, y, x); }

int wscrl(WINDOW *w, int n)
{
    if (!w || !w->scroll)
        return ERR;
    int top = w->top, bot = w->bot, h = bot - top + 1;
    if (n == 0 || h <= 0)
        return OK;
    if (n >= h || -n >= h) {
        for (int y = top; y <= bot; y++)
            blank(at(w, y, 0), w->cols, blank_attr(w));
        return OK;
    }
    if (n > 0) {
        for (int y = top; y <= bot - n; y++)
            memcpy(at(w, y, 0), at(w, y + n, 0), sizeof(cell) * w->cols);
        for (int y = bot - n + 1; y <= bot; y++)
            blank(at(w, y, 0), w->cols, blank_attr(w));
    } else {
        n = -n;
        for (int y = bot; y >= top + n; y--)
            memcpy(at(w, y, 0), at(w, y - n, 0), sizeof(cell) * w->cols);
        for (int y = top; y < top + n; y++)
            blank(at(w, y, 0), w->cols, blank_attr(w));
    }
    return OK;
}

int scrl(int n) { return wscrl(stdscr, n); }
int scroll(WINDOW *w) { return wscrl(w, 1); }

int wsetscrreg(WINDOW *w, int top, int bot)
{
    if (top < 0 || bot >= w->rows || top > bot)
        return ERR;
    w->top = top;
    w->bot = bot;
    return OK;
}

int setscrreg(int top, int bot) { return wsetscrreg(stdscr, top, bot); }

/* Down a line: scrolling at the bottom of the region if allowed. */
static int newline(WINDOW *w)
{
    if (w->cy == w->bot && w->scroll) {
        wscrl(w, 1);
        return OK;
    }
    if (w->cy + 1 >= w->rows)
        return ERR;
    w->cy++;
    return OK;
}

static int put_cell(WINDOW *w, unsigned ch, attr_t a)
{
    if (ch == '\n') {
        wclrtoeol(w);
        w->cx = 0;
        return newline(w);
    }
    if (ch == '\r') {
        w->cx = 0;
        return OK;
    }
    if (ch == '\b') {
        if (w->cx > 0)
            w->cx--;
        return OK;
    }
    if (ch == '\t') {
        int tab = TABSIZE > 0 ? TABSIZE : 8;
        do
            if (put_cell(w, ' ', a) == ERR)
                return ERR;
        while (w->cx % tab && w->cx);
        return OK;
    }
    if (ch < 32 || ch == 127) {         /* as ^X */
        put_cell(w, '^', a);
        return put_cell(w, ch == 127 ? '?' : ch + 64, a);
    }
    cell *c = at(w, w->cy, w->cx);
    if (!c)
        return ERR;
    c->ch = ch;
    c->attr = a;
    if (++w->cx >= w->cols) {
        w->cx = 0;
        if (newline(w) == ERR) {
            w->cx = w->cols - 1;        /* the bottom right corner, no scrolling */
            return ERR;
        }
    }
    return OK;
}

static attr_t merge(WINDOW *w, chtype c)
{
    attr_t a = (c & A_ATTRIBUTES) | w->attrs;
    if (c & A_COLOR)
        a = (a & ~A_COLOR) | (c & A_COLOR);
    else if (!(w->attrs & A_COLOR))
        a |= w->bkgd & A_COLOR;
    return a | (w->bkgd & A_ATTRIBUTES & ~A_COLOR);
}

int waddch(WINDOW *w, chtype c)
{
    if (!w)
        return ERR;
    unsigned ch = (unsigned)(c & A_CHARTEXT);
    return put_cell(w, ch ? ch : ' ', merge(w, c));
}

int addch(chtype c) { return waddch(stdscr, c); }
int mvaddch(int y, int x, chtype c) { return move(y, x) == OK ? addch(c) : ERR; }
int mvwaddch(WINDOW *w, int y, int x, chtype c) { return wmove(w, y, x) == OK ? waddch(w, c) : ERR; }
int wechochar(WINDOW *w, chtype c) { int r = waddch(w, c); wrefresh(w); return r; }
int echochar(chtype c) { return wechochar(stdscr, c); }

int waddnstr(WINDOW *w, const char *s, int n)
{
    if (!w || !s)
        return ERR;
    const unsigned char *p = (const unsigned char *)s;
    int count = 0;
    while (*p && (n < 0 || count < n)) {
        unsigned c = *p++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more)
            c &= 0x3f >> more;
        while (more-- && (*p & 0xc0) == 0x80)
            c = c << 6 | (*p++ & 0x3f);
        if (put_cell(w, c, merge(w, 0)) == ERR)
            return ERR;
        count++;
    }
    return OK;
}

int waddstr(WINDOW *w, const char *s) { return waddnstr(w, s, -1); }
int addstr(const char *s) { return waddstr(stdscr, s); }
int addnstr(const char *s, int n) { return waddnstr(stdscr, s, n); }
int mvaddstr(int y, int x, const char *s) { return move(y, x) == OK ? addstr(s) : ERR; }
int mvaddnstr(int y, int x, const char *s, int n) { return move(y, x) == OK ? addnstr(s, n) : ERR; }
int mvwaddstr(WINDOW *w, int y, int x, const char *s) { return wmove(w, y, x) == OK ? waddstr(w, s) : ERR; }
int mvwaddnstr(WINDOW *w, int y, int x, const char *s, int n)
{
    return wmove(w, y, x) == OK ? waddnstr(w, s, n) : ERR;
}

/* chtype strings: as they are, no wrapping, the cursor stays */
int waddchnstr(WINDOW *w, const chtype *s, int n)
{
    for (int x = w->cx, i = 0; x < w->cols && s[i] && (n < 0 || i < n); x++, i++) {
        cell *c = at(w, w->cy, x);
        c->ch = (unsigned)(s[i] & A_CHARTEXT);
        c->attr = s[i] & A_ATTRIBUTES;
    }
    return OK;
}

int waddchstr(WINDOW *w, const chtype *s) { return waddchnstr(w, s, -1); }
int addchstr(const chtype *s) { return waddchstr(stdscr, s); }

int vw_printw(WINDOW *w, const char *fmt, va_list ap)
{
    char b[2048];
    vsnprintf(b, sizeof(b), fmt, ap);
    return waddstr(w, b);
}

int vwprintw(WINDOW *w, const char *fmt, va_list ap) { return vw_printw(w, fmt, ap); }

int wprintw(WINDOW *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vw_printw(w, fmt, ap);
    va_end(ap);
    return r;
}

int printw(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vw_printw(stdscr, fmt, ap);
    va_end(ap);
    return r;
}

int mvprintw(int y, int x, const char *fmt, ...)
{
    if (move(y, x) != OK)
        return ERR;
    va_list ap;
    va_start(ap, fmt);
    int r = vw_printw(stdscr, fmt, ap);
    va_end(ap);
    return r;
}

int mvwprintw(WINDOW *w, int y, int x, const char *fmt, ...)
{
    if (wmove(w, y, x) != OK)
        return ERR;
    va_list ap;
    va_start(ap, fmt);
    int r = vw_printw(w, fmt, ap);
    va_end(ap);
    return r;
}

int whline(WINDOW *w, chtype c, int n)
{
    if (!(c & A_CHARTEXT))
        c |= ACS_HLINE;
    for (int i = 0; i < n && w->cx + i < w->cols; i++) {
        cell *cl = at(w, w->cy, w->cx + i);
        cl->ch = (unsigned)(c & A_CHARTEXT);
        cl->attr = merge(w, c);
    }
    return OK;
}

int hline(chtype c, int n) { return whline(stdscr, c, n); }
int mvhline(int y, int x, chtype c, int n) { return move(y, x) == OK ? hline(c, n) : ERR; }
int mvwhline(WINDOW *w, int y, int x, chtype c, int n) { return wmove(w, y, x) == OK ? whline(w, c, n) : ERR; }

int wvline(WINDOW *w, chtype c, int n)
{
    if (!(c & A_CHARTEXT))
        c |= ACS_VLINE;
    for (int i = 0; i < n && w->cy + i < w->rows; i++) {
        cell *cl = at(w, w->cy + i, w->cx);
        cl->ch = (unsigned)(c & A_CHARTEXT);
        cl->attr = merge(w, c);
    }
    return OK;
}

int vline(chtype c, int n) { return wvline(stdscr, c, n); }
int mvvline(int y, int x, chtype c, int n) { return move(y, x) == OK ? wvline(stdscr, c, n) : ERR; }
int mvwvline(WINDOW *w, int y, int x, chtype c, int n) { return wmove(w, y, x) == OK ? wvline(w, c, n) : ERR; }

static void set_cell(WINDOW *w, int y, int x, chtype c)
{
    cell *cl = at(w, y, x);
    if (cl) {
        cl->ch = (unsigned)(c & A_CHARTEXT);
        cl->attr = merge(w, c);
    }
}

int wborder(WINDOW *w, chtype ls, chtype rs, chtype ts, chtype bs,
            chtype tl, chtype tr, chtype bl, chtype br)
{
    if (!(ls & A_CHARTEXT)) ls |= ACS_VLINE;
    if (!(rs & A_CHARTEXT)) rs |= ACS_VLINE;
    if (!(ts & A_CHARTEXT)) ts |= ACS_HLINE;
    if (!(bs & A_CHARTEXT)) bs |= ACS_HLINE;
    if (!(tl & A_CHARTEXT)) tl |= ACS_ULCORNER;
    if (!(tr & A_CHARTEXT)) tr |= ACS_URCORNER;
    if (!(bl & A_CHARTEXT)) bl |= ACS_LLCORNER;
    if (!(br & A_CHARTEXT)) br |= ACS_LRCORNER;
    int b = w->rows - 1, r = w->cols - 1;
    for (int x = 1; x < r; x++) {
        set_cell(w, 0, x, ts);
        set_cell(w, b, x, bs);
    }
    for (int y = 1; y < b; y++) {
        set_cell(w, y, 0, ls);
        set_cell(w, y, r, rs);
    }
    set_cell(w, 0, 0, tl);
    set_cell(w, 0, r, tr);
    set_cell(w, b, 0, bl);
    set_cell(w, b, r, br);
    return OK;
}

int border(chtype ls, chtype rs, chtype ts, chtype bs, chtype tl, chtype tr, chtype bl, chtype br)
{
    return wborder(stdscr, ls, rs, ts, bs, tl, tr, bl, br);
}

int box(WINDOW *w, chtype v, chtype h) { return wborder(w, v, v, h, h, 0, 0, 0, 0); }

/* ---- inserting, deleting, reading back ---- */

int winsch(WINDOW *w, chtype c)
{
    cell *row = at(w, w->cy, 0);
    if (!row)
        return ERR;
    memmove(row + w->cx + 1, row + w->cx, sizeof(cell) * (w->cols - w->cx - 1));
    row[w->cx].ch = (unsigned)(c & A_CHARTEXT) ? (unsigned)(c & A_CHARTEXT) : ' ';
    row[w->cx].attr = merge(w, c);
    return OK;
}

int insch(chtype c) { return winsch(stdscr, c); }
int mvinsch(int y, int x, chtype c) { return move(y, x) == OK ? insch(c) : ERR; }

int wdelch(WINDOW *w)
{
    cell *row = at(w, w->cy, 0);
    if (!row)
        return ERR;
    memmove(row + w->cx, row + w->cx + 1, sizeof(cell) * (w->cols - w->cx - 1));
    blank(row + w->cols - 1, 1, blank_attr(w));
    return OK;
}

int delch(void) { return wdelch(stdscr); }
int mvdelch(int y, int x) { return move(y, x) == OK ? delch() : ERR; }

int winsdelln(WINDOW *w, int n)
{
    if (w->cy < w->top || w->cy > w->bot)
        return ERR;
    int top = w->top, sc = w->scroll;
    w->top = w->cy;
    w->scroll = 1;
    wscrl(w, -n);
    w->top = top;
    w->scroll = sc;
    return OK;
}

int winsertln(WINDOW *w) { return winsdelln(w, 1); }
int insertln(void) { return winsertln(stdscr); }
int wdeleteln(WINDOW *w) { return winsdelln(w, -1); }
int deleteln(void) { return wdeleteln(stdscr); }

chtype winch(WINDOW *w)
{
    cell *c = at(w, w->cy, w->cx);
    return c ? (chtype)c->ch | c->attr : (chtype)ERR;
}

chtype inch(void) { return winch(stdscr); }
chtype mvinch(int y, int x) { return move(y, x) == OK ? inch() : (chtype)ERR; }
chtype mvwinch(WINDOW *w, int y, int x) { return wmove(w, y, x) == OK ? winch(w) : (chtype)ERR; }

int winnstr(WINDOW *w, char *s, int n)
{
    int i = 0;
    for (int x = w->cx; x < w->cols && (n < 0 || i < n); x++) {
        unsigned ch = at(w, w->cy, x)->ch;
        s[i++] = ch < 128 ? (char)ch : '?';
    }
    s[i] = 0;
    return i;
}

int instr(char *s) { return winnstr(stdscr, s, -1); }

/* ---- attributes and the background ---- */

int wattron(WINDOW *w, attr_t a)
{
    if (a & A_COLOR)
        w->attrs &= ~A_COLOR;
    w->attrs |= a & A_ATTRIBUTES;
    return OK;
}

int wattroff(WINDOW *w, attr_t a) { w->attrs &= ~(a & A_ATTRIBUTES); return OK; }
int wattrset(WINDOW *w, attr_t a) { w->attrs = a & A_ATTRIBUTES; return OK; }
int attron(attr_t a) { return wattron(stdscr, a); }
int attroff(attr_t a) { return wattroff(stdscr, a); }
int attrset(attr_t a) { return wattrset(stdscr, a); }
int wcolor_set(WINDOW *w, short p, void *o) { (void)o; w->attrs = (w->attrs & ~A_COLOR) | COLOR_PAIR(p); return OK; }
int color_set(short p, void *o) { return wcolor_set(stdscr, p, o); }
int wstandout(WINDOW *w) { return wattron(w, A_STANDOUT); }
int wstandend(WINDOW *w) { return wattrset(w, A_NORMAL); }
int standout(void) { return wstandout(stdscr); }
int standend(void) { return wstandend(stdscr); }

void wbkgdset(WINDOW *w, chtype c) { w->bkgd = c & A_ATTRIBUTES; }
void bkgdset(chtype c) { wbkgdset(stdscr, c); }
chtype getbkgd(WINDOW *w) { return w->bkgd | ' '; }
int wbkgdset_attr(WINDOW *w, attr_t a) { wbkgdset(w, a); return OK; }

int wbkgd(WINDOW *w, chtype c)
{
    attr_t old = w->bkgd, a = c & A_ATTRIBUTES;
    for (int y = 0; y < w->rows; y++)
        for (int x = 0; x < w->cols; x++) {
            cell *cl = at(w, y, x);
            cl->attr = (cl->attr & ~old) | a;
            if (!(cl->attr & A_COLOR) || (cl->attr & A_COLOR) == (old & A_COLOR))
                cl->attr = (cl->attr & ~A_COLOR) | (a & A_COLOR);
        }
    w->bkgd = a;
    return OK;
}

int bkgd(chtype c) { return wbkgd(stdscr, c); }

/* ---- erasing ---- */

int wclrtoeol(WINDOW *w)
{
    cell *c = at(w, w->cy, w->cx);
    if (c)
        blank(c, w->cols - w->cx, blank_attr(w));
    return OK;
}

int clrtoeol(void) { return wclrtoeol(stdscr); }

int wclrtobot(WINDOW *w)
{
    wclrtoeol(w);
    for (int y = w->cy + 1; y < w->rows; y++)
        blank(at(w, y, 0), w->cols, blank_attr(w));
    return OK;
}

int clrtobot(void) { return wclrtobot(stdscr); }

int werase(WINDOW *w)
{
    if (!w)
        return ERR;
    for (int y = 0; y < w->rows; y++)
        blank(at(w, y, 0), w->cols, blank_attr(w));
    w->cy = w->cx = 0;
    return OK;
}

int erase(void) { return werase(stdscr); }
int wclear(WINDOW *w) { werase(w); w->clear = 1; return OK; }
int clear(void) { return wclear(stdscr); }

/* ---- refresh: send what changed ---- */

/* A refresh copies only the lines changed (touched) since the last one. */
int wtouchln(WINDOW *w, int y, int n, int changed)
{
    if (!w || y < 0 || y > w->rows)
        return ERR;
    for (int i = y; i < y + n && i < w->rows; i++)
        w->dirty[i] = changed != 0;
    return OK;
}

int touchwin(WINDOW *w) { return wtouchln(w, 0, w->rows, 1); }
int untouchwin(WINDOW *w) { return wtouchln(w, 0, w->rows, 0); }
int touchline(WINDOW *w, int s, int n) { return wtouchln(w, s, n, 1); }

bool is_linetouched(WINDOW *w, int l)
{
    return l >= 0 && l < w->rows && w->dirty[l];
}

bool is_wintouched(WINDOW *w)
{
    for (int y = 0; y < w->rows; y++)
        if (w->dirty[y])
            return true;
    return false;
}
int redrawwin(WINDOW *w) { (void)w; full_redraw = 1; return OK; }
int wredrawln(WINDOW *w, int b, int n) { (void)w; (void)b; (void)n; full_redraw = 1; return OK; }

int wnoutrefresh(WINDOW *w)
{
    if (!w || !newscr)
        return ERR;
    if (w == curscr) {
        full_redraw = 1;
        return OK;
    }
    if (w->clear) {
        full_redraw = 1;
        w->clear = 0;
    }
    for (int y = 0; y < w->rows; y++) {
        int sy = w->y0 + y;
        if (!w->dirty[y])
            continue;
        w->dirty[y] = 0;
        if (sy < 0 || sy >= rows)
            continue;
        for (int x = 0; x < w->cols; x++) {
            int sx = w->x0 + x;
            if (sx < 0 || sx >= cols)
                continue;
            newscr[sy * cols + sx] = w->cells[y * w->stride + x];
        }
    }
    if (!w->leave) {
        new_y = w->y0 + w->cy;
        new_x = w->x0 + w->cx;
    }
    return OK;
}

/* A refresh after endwin (a shell escape, say) goes back to the screen. */
static void resume(void)
{
    set_tio();
    active = 1;
    enter_screen();
    catch_signals();
}

static int same(const cell *a, const cell *b)
{
    return a->ch == b->ch && a->attr == b->attr;
}

int doupdate(void)
{
    if (!started)
        return ERR;
    if (!active)
        resume();
    static int last_y = -1, last_x = -1;   /* where we last left the cursor */
    int start = olen;
    attr_t at_now = (attr_t)-1;
    if (full_redraw) {
        cap(c_sgr0);
        at_now = A_NORMAL;
        cap(c_clear);
        blank(cur, rows * cols, A_NORMAL);
        full_redraw = 0;
    }
    /* a terminal that scrolls when the last cell is written never gets it */
    int last_ok = !f_am || f_xenl;
    for (int y = 0; y < rows; y++) {
        cell *v = &newscr[y * cols], *p = &cur[y * cols];
        int width = y == rows - 1 && !last_ok ? cols - 1 : cols;
        int x = 0;
        while (x < width) {
            if (same(&v[x], &p[x])) {
                x++;
                continue;
            }
            /* a run of changes (small gaps included: cheaper than moving) */
            int end = x, gap = 0;
            for (int k = x; k < width && gap < 6; k++) {
                if (!same(&v[k], &p[k])) {
                    end = k;
                    gap = 0;
                } else {
                    gap++;
                }
            }
            /* blanks to the end of the line: el is shorter */
            int tail = end;
            if (c_el && end == width - 1) {
                attr_t ba = v[end].attr;
                tail = end;
                while (tail >= x && v[tail].ch == ' ' && v[tail].attr == ba)
                    tail--;
                if (end - tail < 4 || (ba != A_NORMAL && !f_bce))
                    tail = end;
            }
            goto_yx(y, x);
            for (int k = x; k <= tail; k++) {
                if (v[k].attr != at_now) {
                    sgr(v[k].attr);
                    at_now = v[k].attr;
                }
                put_utf8(v[k].ch ? v[k].ch : ' ');
                p[k] = v[k];
            }
            if (tail < end) {
                if (v[end].attr != at_now) {
                    sgr(v[end].attr);
                    at_now = v[end].attr;
                }
                cap(c_el);
                for (int k = tail + 1; k <= end; k++)
                    p[k] = v[k];
            }
            x = end + 1;
        }
    }
    if (at_now != A_NORMAL && at_now != (attr_t)-1)
        cap(c_sgr0);
    int cy = new_y < rows ? new_y : rows - 1, cx = new_x < cols ? new_x : cols - 1;
    if (olen == start && cy == last_y && cx == last_x) {
        oflush();                       /* nothing changed: nothing more to send */
        return OK;
    }
    goto_yx(cy, cx);
    last_y = cy;
    last_x = cx;
    oflush();
    return OK;
}

int wrefresh(WINDOW *w)
{
    if (wnoutrefresh(w) == ERR)
        return ERR;
    return doupdate();
}

int refresh(void) { return wrefresh(stdscr); }

/* ---- input ---- */

static const struct {
    const char *cap;
    int key;
} keycaps[] = {
    {"kcuu1", KEY_UP}, {"kcud1", KEY_DOWN}, {"kcub1", KEY_LEFT}, {"kcuf1", KEY_RIGHT},
    {"khome", KEY_HOME}, {"kend", KEY_END}, {"kpp", KEY_PPAGE}, {"knp", KEY_NPAGE},
    {"kdch1", KEY_DC}, {"kich1", KEY_IC}, {"kbs", KEY_BACKSPACE}, {"kcbt", KEY_BTAB},
    {"kent", KEY_ENTER}, {"kil1", KEY_IL}, {"kdl1", KEY_DL},
    {"kf1", KEY_F(1)}, {"kf2", KEY_F(2)}, {"kf3", KEY_F(3)}, {"kf4", KEY_F(4)},
    {"kf5", KEY_F(5)}, {"kf6", KEY_F(6)}, {"kf7", KEY_F(7)}, {"kf8", KEY_F(8)},
    {"kf9", KEY_F(9)}, {"kf10", KEY_F(10)}, {"kf11", KEY_F(11)}, {"kf12", KEY_F(12)},
};

/* Wait up to ms (-1: forever) for a byte; ERR on timeout, -2 on SIGWINCH. */
static int read_byte(int ms)
{
    for (;;) {
        if (got_winch)
            return -2;
        struct pollfd p = { in_fd, POLLIN, 0 };
        int r = poll(&p, 1, ms);
        if (r < 0 && errno == EINTR) {
            if (got_winch)
                return -2;
            continue;
        }
        if (r <= 0)
            return ERR;
        unsigned char c;
        long n = read(in_fd, &c, 1);
        if (n == 1)
            return c;
        if (n < 0 && errno == EINTR)
            continue;
        return ERR;
    }
}

/* The usual ANSI/xterm sequences, for keys the entry doesn't name. */
static int ansi_key(const char *s)
{
    if (s[0] == 'O' && s[1] && !s[2]) {
        switch (s[1]) {
        case 'P': return KEY_F(1);
        case 'Q': return KEY_F(2);
        case 'R': return KEY_F(3);
        case 'S': return KEY_F(4);
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        case 'M': return KEY_ENTER;
        }
        return ERR;
    }
    if (s[0] != '[')
        return ERR;
    int num = 0;
    const char *p = s + 1;
    while (*p >= '0' && *p <= '9')
        num = num * 10 + (*p++ - '0');  /* (modifiers after ; are dropped) */
    while (*p && !(*p >= 0x40 && *p <= 0x7e))
        p++;
    switch (*p) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case 'Z': return KEY_BTAB;
    case '~':
        switch (num) {
        case 1: case 7: return KEY_HOME;
        case 4: case 8: return KEY_END;
        case 2: return KEY_IC;
        case 3: return KEY_DC;
        case 5: return KEY_PPAGE;
        case 6: return KEY_NPAGE;
        case 11: case 12: case 13: case 14: case 15: return KEY_F(num - 10);
        case 17: case 18: case 19: case 20: case 21: return KEY_F(num - 11);
        case 23: case 24: return KEY_F(num - 12);
        }
    }
    return ERR;
}

/* What follows ESC: a key sequence, or just ESC. */
static int escape(void)
{
    char seq[24];
    int n = 0;
    seq[n++] = 033;
    int c = read_byte(ESCDELAY);
    if (c < 0) {
        if (c == -2 && npushed < 8)
            pushed[npushed++] = KEY_RESIZE;
        return 27;
    }
    seq[n++] = (char)c;
    if (c == '[' || c == 'O') {
        for (;;) {
            c = read_byte(ESCDELAY);
            if (c < 0 || n >= (int)sizeof(seq) - 1)
                break;
            seq[n++] = (char)c;
            if (seq[1] == 'O' || (c >= 0x40 && c <= 0x7e))
                break;
        }
    } else {
        return c | 0x200;               /* (Alt-c: rarely useful; distinct from c) */
    }
    seq[n] = 0;
    for (size_t i = 0; i < sizeof keycaps / sizeof keycaps[0]; i++) {
        const char *k = tigetstr(keycaps[i].cap);
        if (k && !strcmp(k, seq))
            return keycaps[i].key;
    }
    return ansi_key(seq + 1);
}

bool has_key(int key)
{
    for (size_t i = 0; i < sizeof keycaps / sizeof keycaps[0]; i++)
        if (keycaps[i].key == key && tigetstr(keycaps[i].cap))
            return true;
    return false;
}

/* The window changed size? Then the screens and stdscr follow. */
static int check_resize(void)
{
    got_winch = 0;
    int r, c;
    struct winsize ws;
    if (ioctl(out_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 1 && ws.ws_col > 1) {
        r = ws.ws_row;
        c = ws.ws_col;
    } else {
        measure(&r, &c);
    }
    if (!is_term_resized(r, c))
        return 0;
    resize_term(r, c);
    return 1;
}

int wgetch(WINDOW *w)
{
    if (!w)
        return ERR;
    if (active)
        wrefresh(w);                    /* what was drawn shows before we wait */
    if (npushed) {
        int c = pushed[--npushed];
        return c;
    }
    if (got_winch && check_resize())
        return KEY_RESIZE;
    for (;;) {
        int c = read_byte(w->delay_ms);
        if (c == -2) {
            if (check_resize())
                return KEY_RESIZE;
            continue;
        }
        if (c == ERR)
            return ERR;
        if (w->keypad) {
            if (c == 27) {
                c = escape();
                if (c == ERR)
                    continue;           /* a sequence we don't know */
            } else if (c == 127 || c == 8) {
                c = KEY_BACKSPACE;
            } else if (c == '\r' && !(prog_tio.c_iflag & ICRNL)) {
                c = '\n';
            }
        }
        if (do_echo && c < 0x100 && c >= ' ' && c != 127) {
            waddch(w, (chtype)c);
            wrefresh(w);
        }
        return c;
    }
}

int getch(void) { return wgetch(stdscr); }
int mvgetch(int y, int x) { return move(y, x) == OK ? getch() : ERR; }
int mvwgetch(WINDOW *w, int y, int x) { return wmove(w, y, x) == OK ? wgetch(w) : ERR; }

int ungetch(int c)
{
    if (npushed >= 8)
        return ERR;
    pushed[npushed++] = c;
    return OK;
}

int wgetnstr(WINDOW *w, char *s, int n)
{
    int echo_was = do_echo, len = 0, y0 = w->cy, x0 = w->cx;
    do_echo = 0;
    if (n < 0)
        n = 1023;
    for (;;) {
        int c = wgetch(w);
        if (c == ERR && w->delay_ms >= 0) {
            s[len] = 0;
            do_echo = echo_was;
            return ERR;
        }
        if (c == KEY_RESIZE || c == ERR)
            continue;
        if (c == '\n' || c == '\r' || c == KEY_ENTER)
            break;
        if (c == KEY_BACKSPACE || c == KEY_LEFT || c == 127 || c == 8 ||
            c == (unsigned char)erasechar()) {
            if (len > 0) {
                do len--;
                while (len > 0 && ((unsigned char)s[len] & 0xc0) == 0x80);
                if (echo_was) {
                    if (w->cx > 0) w->cx--;
                    else if (w->cy > y0) { w->cy--; w->cx = w->cols - 1; }
                    cell *cl = at(w, w->cy, w->cx);
                    if (cl) { cl->ch = ' '; cl->attr = merge(w, 0); }
                }
            } else {
                beep();
            }
            continue;
        }
        if (c == (unsigned char)killchar()) {
            len = 0;
            if (echo_was) {
                wmove(w, y0, x0);
                wclrtoeol(w);
            }
            continue;
        }
        if (c >= 0x100 || c < ' ')
            continue;
        if (len >= n) {
            beep();
            continue;
        }
        s[len++] = (char)c;
        if (echo_was && ((unsigned char)c < 0x80 || ((unsigned char)c & 0xc0) == 0xc0)) {
            /* a UTF-8 character shows when its last byte comes */
            int need = (unsigned char)c >= 0xf0 ? 3 : (unsigned char)c >= 0xe0 ? 2 :
                       (unsigned char)c >= 0xc0 ? 1 : 0;
            if (!need)
                waddch(w, (chtype)c);
            else {
                int start = len - 1;
                while (need-- > 0) {
                    int d = wgetch(w);
                    if (d < 0x80 || d >= 0x100 || len >= n) break;
                    s[len++] = (char)d;
                }
                s[len] = 0;
                waddnstr(w, s + start, -1);
            }
        }
    }
    s[len] = 0;
    do_echo = echo_was;
    return OK;
}

int wgetstr(WINDOW *w, char *s) { return wgetnstr(w, s, -1); }
int getstr(char *s) { return wgetstr(stdscr, s); }
int getnstr(char *s, int n) { return wgetnstr(stdscr, s, n); }
int mvgetstr(int y, int x, char *s) { return move(y, x) == OK ? getstr(s) : ERR; }
int mvwgetstr(WINDOW *w, int y, int x, char *s) { return wmove(w, y, x) == OK ? wgetstr(w, s) : ERR; }

static int vwscanw(WINDOW *w, const char *fmt, va_list ap)
{
    char buf[1024];
    if (wgetnstr(w, buf, sizeof buf - 1) == ERR)
        return ERR;
    return vsscanf(buf, fmt, ap);
}

int wscanw(WINDOW *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vwscanw(w, fmt, ap);
    va_end(ap);
    return r;
}

int scanw(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vwscanw(stdscr, fmt, ap);
    va_end(ap);
    return r;
}

const char *keyname(int key)
{
    static char buf[16];
    static const struct { int key; const char *name; } names[] = {
        {KEY_DOWN, "KEY_DOWN"}, {KEY_UP, "KEY_UP"}, {KEY_LEFT, "KEY_LEFT"},
        {KEY_RIGHT, "KEY_RIGHT"}, {KEY_HOME, "KEY_HOME"}, {KEY_BACKSPACE, "KEY_BACKSPACE"},
        {KEY_DL, "KEY_DL"}, {KEY_IL, "KEY_IL"}, {KEY_DC, "KEY_DC"}, {KEY_IC, "KEY_IC"},
        {KEY_NPAGE, "KEY_NPAGE"}, {KEY_PPAGE, "KEY_PPAGE"}, {KEY_ENTER, "KEY_ENTER"},
        {KEY_BTAB, "KEY_BTAB"}, {KEY_END, "KEY_END"}, {KEY_RESIZE, "KEY_RESIZE"},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].key == key)
            return names[i].name;
    if (key >= KEY_F0 && key <= KEY_F(63)) {
        snprintf(buf, sizeof buf, "KEY_F(%d)", key - KEY_F0);
        return buf;
    }
    if (key < 0 || key > 0x3ff)
        return NULL;
    if (key >= 0x200)
        snprintf(buf, sizeof buf, "M-%c", key & 0xff);
    else if (key == 127)
        return "^?";
    else if (key < 32)
        snprintf(buf, sizeof buf, "^%c", key + 64);
    else
        snprintf(buf, sizeof buf, "%c", key);
    return buf;
}
