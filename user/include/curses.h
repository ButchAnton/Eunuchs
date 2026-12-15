#ifndef _CURSES_H
#define _CURSES_H

/*
 * curses: full-screen terminal programs (top), on terminfo (term.h): the
 * terminal named by $TERM is looked up in /etc/terminfo, and everything
 * curses sends (cursor addressing, clearing, attributes, colors, the
 * alternate screen) and the keys it decodes come from its entry. A terminal
 * without cursor addressing (dumb) is refused.
 *
 * Each window has its own cells (a subwindow shares its parent's);
 * wnoutrefresh copies a window into the next screen, and doupdate sends
 * the terminal only what differs from what it shows. Characters are
 * Unicode code points (addstr takes UTF-8); attributes and a color pair
 * ride above them in a chtype.
 *
 * The size comes from TIOCGWINSZ (else $LINES/$COLUMNS, else the entry).
 * When the window changes size (SIGWINCH), getch() resizes stdscr and the
 * screen (resizeterm) and returns KEY_RESIZE; the program draws again.
 */

#include <stdarg.h>
#include <stdbool.h>

typedef unsigned long chtype;           /* code point | attributes | color pair */
typedef chtype attr_t;

#define A_CHARTEXT   0xffffffffUL
#define A_NORMAL     0UL
#define A_BOLD       (1UL << 32)
#define A_DIM        (1UL << 33)
#define A_UNDERLINE  (1UL << 34)
#define A_REVERSE    (1UL << 35)
#define A_BLINK      (1UL << 36)
#define A_ITALIC     (1UL << 37)
#define A_INVIS      (1UL << 38)
#define A_ALTCHARSET 0UL                /* (line drawing is Unicode: no alternate set) */
#define A_PROTECT    0UL
#define A_STANDOUT   (A_REVERSE | A_BOLD)
#define A_ATTRIBUTES (0xffffffffUL << 32)
#define A_COLOR      (0xffUL << 40)
#define COLOR_PAIR(n)   ((chtype)((n) & 0xff) << 40)
#define PAIR_NUMBER(a)  ((int)(((a) >> 40) & 0xff))

#define COLOR_BLACK   0
#define COLOR_RED     1
#define COLOR_GREEN   2
#define COLOR_YELLOW  3
#define COLOR_BLUE    4
#define COLOR_MAGENTA 5
#define COLOR_CYAN    6
#define COLOR_WHITE   7                 /* 8..15: the bright versions; up to 255 */

/* Line drawing (Unicode box drawing; ASCII with $CURSES_ASCII set). */
extern chtype acs_map[];
#define ACS_HLINE    (acs_map[0])
#define ACS_VLINE    (acs_map[1])
#define ACS_ULCORNER (acs_map[2])
#define ACS_URCORNER (acs_map[3])
#define ACS_LLCORNER (acs_map[4])
#define ACS_LRCORNER (acs_map[5])
#define ACS_LTEE     (acs_map[6])
#define ACS_RTEE     (acs_map[7])
#define ACS_TTEE     (acs_map[8])
#define ACS_BTEE     (acs_map[9])
#define ACS_PLUS     (acs_map[10])
#define ACS_BLOCK    (acs_map[11])      /* a full block (bars) */
#define ACS_CKBOARD  (acs_map[12])      /* a shaded block */
#define ACS_BULLET   (acs_map[13])
#define ACS_DIAMOND  (acs_map[14])
#define ACS_DEGREE   (acs_map[15])
#define ACS_UARROW   (acs_map[16])
#define ACS_DARROW   (acs_map[17])
#define ACS_LARROW   (acs_map[18])
#define ACS_RARROW   (acs_map[19])

/* Keys from getch() with keypad() on. */
#define KEY_CODE_YES  0400
#define KEY_DOWN      0402
#define KEY_UP        0403
#define KEY_LEFT      0404
#define KEY_RIGHT     0405
#define KEY_HOME      0406
#define KEY_BACKSPACE 0407
#define KEY_F0        0410
#define KEY_F(n)      (KEY_F0 + (n))
#define KEY_DL        0510
#define KEY_IL        0511
#define KEY_DC        0512
#define KEY_IC        0513
#define KEY_NPAGE     0522
#define KEY_PPAGE     0523
#define KEY_ENTER     0527              /* the keypad's Enter (Return gives '\n') */
#define KEY_BTAB      0541
#define KEY_END       0550
#define KEY_RESIZE    0632
#define ERR (-1)
#define OK  0

typedef struct curses_cell {
    unsigned ch;
    chtype attr;
} curses_cell;

typedef struct curses_window {
    int y0, x0, rows, cols;             /* on the screen */
    int cy, cx;                         /* the cursor, in the window */
    attr_t attrs;
    bool keypad, nodelay;
    int delay_ms;                       /* getch: -1 wait, 0 don't, else this long */
    /* the rest is curses' own */
    curses_cell *cells;                 /* row y starts at cells + y * stride */
    int stride;
    unsigned char *dirty;               /* lines changed since the last refresh */
    struct curses_window *parent;       /* a subwindow's; it shares the cells */
    int py, px;                         /* where in the parent */
    int nsubs;
    bool scroll, leave, clear, sync;
    int top, bot;                       /* the scrolling region */
    attr_t bkgd;                        /* blanks: ' ' with these attributes */
} WINDOW;

typedef struct screen SCREEN;

extern WINDOW *stdscr, *curscr;
extern int LINES, COLS, COLORS, COLOR_PAIRS, TABSIZE, ESCDELAY;

/* starting and stopping */
WINDOW *initscr(void);
int endwin(void);
bool isendwin(void);
int resizeterm(int lines, int cols);
int resize_term(int lines, int cols);
bool is_term_resized(int lines, int cols);
const char *termname(void);
const char *longname(void);
int baudrate(void);
char erasechar(void);
char killchar(void);
bool has_ic(void);
bool has_il(void);

/* modes */
int cbreak(void);
int nocbreak(void);
int raw(void);
int noraw(void);
int echo(void);
int noecho(void);
int nl(void);
int nonl(void);
int halfdelay(int tenths);
int keypad(WINDOW *w, bool on);
int nodelay(WINDOW *w, bool on);
void wtimeout(WINDOW *w, int ms);
void timeout(int ms);
int notimeout(WINDOW *w, bool on);
int intrflush(WINDOW *w, bool on);
int meta(WINDOW *w, bool on);
int idlok(WINDOW *w, bool on);
void idcok(WINDOW *w, bool on);
int leaveok(WINDOW *w, bool on);
void immedok(WINDOW *w, bool on);
int scrollok(WINDOW *w, bool on);
int clearok(WINDOW *w, bool on);
int typeahead(int fd);
int def_prog_mode(void);
int def_shell_mode(void);
int reset_prog_mode(void);
int reset_shell_mode(void);
int savetty(void);
int resetty(void);
int curs_set(int visibility);           /* 0 hidden, 1 normal, 2 very visible; returns the old one */
int napms(int ms);
int beep(void);
int flash(void);
int flushinp(void);

/* colors */
int start_color(void);
bool has_colors(void);
bool can_change_color(void);
int use_default_colors(void);
int assume_default_colors(int fg, int bg);
int init_pair(short pair, short fg, short bg);     /* -1: the terminal's default */
int pair_content(short pair, short *fg, short *bg);
int init_color(short color, short r, short g, short b);
int color_content(short color, short *r, short *g, short *b);

/* windows */
WINDOW *newwin(int rows, int cols, int y, int x);  /* 0 rows or cols: to the edge */
WINDOW *subwin(WINDOW *orig, int rows, int cols, int y, int x);   /* y, x on the screen */
WINDOW *derwin(WINDOW *orig, int rows, int cols, int y, int x);   /* y, x in orig */
WINDOW *dupwin(WINDOW *w);
int delwin(WINDOW *w);
int mvwin(WINDOW *w, int y, int x);
int mvderwin(WINDOW *w, int y, int x);
int wresize(WINDOW *w, int rows, int cols);
void wsyncup(WINDOW *w);
void wsyncdown(WINDOW *w);
int syncok(WINDOW *w, bool on);
int overlay(const WINDOW *src, WINDOW *dst);
int overwrite(const WINDOW *src, WINDOW *dst);

/* refreshing */
int wrefresh(WINDOW *w);                /* wnoutrefresh and doupdate */
int refresh(void);
int wnoutrefresh(WINDOW *w);
int doupdate(void);
int redrawwin(WINDOW *w);
int wredrawln(WINDOW *w, int beg, int n);
int touchwin(WINDOW *w);
int untouchwin(WINDOW *w);
int touchline(WINDOW *w, int start, int n);
int wtouchln(WINDOW *w, int y, int n, int changed);
bool is_wintouched(WINDOW *w);
bool is_linetouched(WINDOW *w, int line);

/* erasing */
int werase(WINDOW *w);
int erase(void);
int wclear(WINDOW *w);
int clear(void);                        /* erase, and repaint everything next refresh */
int wclrtoeol(WINDOW *w);
int clrtoeol(void);
int wclrtobot(WINDOW *w);
int clrtobot(void);

/* moving and writing */
int wmove(WINDOW *w, int y, int x);
int move(int y, int x);
int waddch(WINDOW *w, chtype c);
int addch(chtype c);
int mvaddch(int y, int x, chtype c);
int mvwaddch(WINDOW *w, int y, int x, chtype c);
int wechochar(WINDOW *w, chtype c);
int echochar(chtype c);
int waddnstr(WINDOW *w, const char *s, int n);    /* UTF-8; n < 0: all */
int waddstr(WINDOW *w, const char *s);
int addstr(const char *s);
int addnstr(const char *s, int n);
int mvaddstr(int y, int x, const char *s);
int mvaddnstr(int y, int x, const char *s, int n);
int mvwaddstr(WINDOW *w, int y, int x, const char *s);
int mvwaddnstr(WINDOW *w, int y, int x, const char *s, int n);
int waddchnstr(WINDOW *w, const chtype *s, int n);
int waddchstr(WINDOW *w, const chtype *s);
int addchstr(const chtype *s);
int vw_printw(WINDOW *w, const char *fmt, va_list ap);
int vwprintw(WINDOW *w, const char *fmt, va_list ap);
int wprintw(WINDOW *w, const char *fmt, ...);
int printw(const char *fmt, ...);
int mvprintw(int y, int x, const char *fmt, ...);
int mvwprintw(WINDOW *w, int y, int x, const char *fmt, ...);
int whline(WINDOW *w, chtype c, int n);
int hline(chtype c, int n);
int mvhline(int y, int x, chtype c, int n);
int mvwhline(WINDOW *w, int y, int x, chtype c, int n);
int wvline(WINDOW *w, chtype c, int n);
int vline(chtype c, int n);
int mvvline(int y, int x, chtype c, int n);
int mvwvline(WINDOW *w, int y, int x, chtype c, int n);
int box(WINDOW *w, chtype v, chtype h);  /* 0: the line-drawing characters */
int wborder(WINDOW *w, chtype ls, chtype rs, chtype ts, chtype bs,
            chtype tl, chtype tr, chtype bl, chtype br);
int border(chtype ls, chtype rs, chtype ts, chtype bs,
           chtype tl, chtype tr, chtype bl, chtype br);

/* inserting, deleting, scrolling, reading back */
int winsch(WINDOW *w, chtype c);
int insch(chtype c);
int mvinsch(int y, int x, chtype c);
int wdelch(WINDOW *w);
int delch(void);
int mvdelch(int y, int x);
int winsdelln(WINDOW *w, int n);        /* > 0 insert lines at the cursor, < 0 delete */
int winsertln(WINDOW *w);
int insertln(void);
int wdeleteln(WINDOW *w);
int deleteln(void);
int wscrl(WINDOW *w, int n);            /* > 0 up */
int scrl(int n);
int scroll(WINDOW *w);
int wsetscrreg(WINDOW *w, int top, int bot);
int setscrreg(int top, int bot);
chtype winch(WINDOW *w);
chtype inch(void);
chtype mvinch(int y, int x);
chtype mvwinch(WINDOW *w, int y, int x);
int winnstr(WINDOW *w, char *s, int n);
int instr(char *s);

/* attributes and the background */
int wattron(WINDOW *w, attr_t a);
int wattroff(WINDOW *w, attr_t a);
int wattrset(WINDOW *w, attr_t a);
int attron(attr_t a);
int attroff(attr_t a);
int attrset(attr_t a);
int wcolor_set(WINDOW *w, short pair, void *opts);
int color_set(short pair, void *opts);
int wstandout(WINDOW *w);
int wstandend(WINDOW *w);
int standout(void);
int standend(void);
void wbkgdset(WINDOW *w, chtype c);
void bkgdset(chtype c);
int wbkgd(WINDOW *w, chtype c);         /* and change every cell's */
int bkgd(chtype c);
chtype getbkgd(WINDOW *w);
int wbkgdset_attr(WINDOW *w, attr_t a); /* (the attributes for erasing) */

/* input */
int wgetch(WINDOW *w);
int getch(void);
int mvgetch(int y, int x);
int mvwgetch(WINDOW *w, int y, int x);
int ungetch(int c);
bool has_key(int key);
int wgetnstr(WINDOW *w, char *s, int n);   /* a line, edited and echoed */
int wgetstr(WINDOW *w, char *s);
int getstr(char *s);
int getnstr(char *s, int n);
int mvgetstr(int y, int x, char *s);
int mvwgetstr(WINDOW *w, int y, int x, char *s);
const char *keyname(int key);
int wscanw(WINDOW *w, const char *fmt, ...);
int scanw(const char *fmt, ...);

#define getyx(w, y, x)    ((y) = (w)->cy, (x) = (w)->cx)
#define getmaxyx(w, y, x) ((y) = (w)->rows, (x) = (w)->cols)
#define getbegyx(w, y, x) ((y) = (w)->y0, (x) = (w)->x0)
#define getparyx(w, y, x) ((y) = (w)->parent ? (w)->py : -1, (x) = (w)->parent ? (w)->px : -1)
#define getcury(w)  ((w)->cy)
#define getcurx(w)  ((w)->cx)
#define getmaxy(w)  ((w)->rows)
#define getmaxx(w)  ((w)->cols)
#define getbegy(w)  ((w)->y0)
#define getbegx(w)  ((w)->x0)
#define getattrs(w) ((int)(w)->attrs)
#define wgetparent(w) ((w)->parent)
#define is_scrollok(w)  ((w)->scroll)
#define is_keypad(w)    ((w)->keypad)
#define is_leaveok(w)   ((w)->leave)
#define is_nodelay(w)   ((w)->delay_ms == 0)

#endif
