/* term.h: the terminfo and termcap interface (see terminfo(3)).
 *
 * setupterm() reads the description of a terminal from /etc/terminfo (or
 * the file $TERMINFO names), written in terminfo source form; there is no
 * compiled database. If the file can't be read, a built-in ANSI entry
 * stands in for any terminal but dumb. lines and cols come from the
 * terminal's window size (TIOCGWINSZ) when it has one, then $LINES and
 * $COLUMNS, then the entry.
 */
#ifndef _TERM_H
#define _TERM_H

#ifndef OK
#define OK  0
#endif
#ifndef ERR
#define ERR (-1)
#endif

typedef struct terminal TERMINAL;
extern TERMINAL *cur_term;
extern char ttytype[];          /* the entry's names, as in its first line */

int setupterm(const char *term, int fd, int *errret);
                                /* term NULL: $TERM. *errret: 1 found,
                                 * 0 no such terminal, -1 no database.
                                 * errret NULL: say why and exit on failure */
int restartterm(const char *term, int fd, int *errret);
TERMINAL *set_curterm(TERMINAL *t);
int del_curterm(TERMINAL *t);
const char *termname(void);
const char *longname(void);     /* the description: the last name */

int tigetflag(const char *cap); /* 1 or 0 */
int tigetnum(const char *cap);  /* -1: absent */
char *tigetstr(const char *cap);/* NULL: absent */

char *tparm(const char *str, ...);      /* up to 9 long (or char *) arguments */
char *tiparm(const char *str, ...);     /* the same */
int tputs(const char *str, int affcnt, int (*putc)(int));
                                /* $<N> padding is skipped */
int putp(const char *str);      /* tputs(str, 1, putchar) */

/* termcap, on the same database: two-letter names (cm, cl, ce, ...) */
extern char PC;
extern char *BC, *UP;
extern short ospeed;
int tgetent(char *bp, const char *name);   /* 1 found, 0 not, -1 no database */
int tgetflag(const char *id);
int tgetnum(const char *id);
char *tgetstr(const char *id, char **area);
char *tgoto(const char *cap, int col, int row);

#endif
