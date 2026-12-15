/* Host test for user/lib/term.c: the terminfo reader (on the real
 * user/etc/terminfo), use= and cancelling, the built-in entry, tparm's
 * parameter language, tputs' padding and the termcap calls. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <term.h>

static int failures, checks;

#define CHECK(cond)                                                         \
    do {                                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)

#define STR(got, want)                                                      \
    do {                                                                    \
        const char *g_ = (got), *w_ = (want);                               \
        checks++;                                                           \
        if (!g_ || strcmp(g_, w_)) {                                        \
            failures++;                                                     \
            fprintf(stderr, "%s:%d: %s gave \"%s\", want \"%s\"\n", __FILE__, __LINE__, \
                    #got, g_ ? g_ : "(null)", w_);                          \
        }                                                                   \
    } while (0)

static char outbuf[256];
static int outlen;
static int collect(int c)
{
    if (outlen < (int)sizeof outbuf - 1)
        outbuf[outlen++] = (char)c;
    outbuf[outlen] = 0;
    return c;
}

int main(void)
{
    int err;
    setenv("TERMINFO", "user/etc/terminfo", 1);
    unsetenv("LINES");
    unsetenv("COLUMNS");

    /* xterm-256color: its own colors, the rest from use=xterm */
    CHECK(setupterm("xterm-256color", -1, &err) == OK && err == 1);
    STR(longname(), "xterm with 256 colors");
    STR(termname(), "xterm-256color");
    CHECK(tigetnum("colors") == 256);
    CHECK(tigetnum("cols") == 80 && tigetnum("lines") == 24);
    CHECK(tigetflag("am") && tigetflag("xenl") && !tigetflag("nosuch"));
    CHECK(tigetnum("nosuch") == -1 && tigetstr("nosuch") == NULL);
    STR(tigetstr("clear"), "\033[H\033[2J");
    STR(tigetstr("kbs"), "\177");
    STR(tigetstr("smkx"), "\033[?1h\033=");
    STR(tparm(tigetstr("cup"), 4L, 9L), "\033[5;10H");
    STR(tparm(tigetstr("setaf"), 1L), "\033[31m");
    STR(tparm(tigetstr("setaf"), 12L), "\033[94m");
    STR(tparm(tigetstr("setaf"), 200L), "\033[38;5;200m");
    STR(tparm(tigetstr("setab"), 3L), "\033[43m");

    /* vt100: padding in the strings, dropped by tputs */
    CHECK(setupterm("vt100", -1, &err) == OK);
    STR(tigetstr("el"), "\033[K$<3>");
    outlen = 0;
    tputs(tparm(tigetstr("cup"), 0L, 0L), 1, collect);
    STR(outbuf, "\033[1;1H");
    CHECK(tigetstr("setaf") == NULL && tigetnum("colors") == -1);
    STR(tigetstr("sgr0"), "\033[m\017$<2>");
    STR(tigetstr("acsc"), "``aaffggjjkkllmmnnooppqqrrssttuuvvwwxxyyzz{{||}}~~");

    /* vt102: use=vt100 with additions */
    CHECK(setupterm("vt102", -1, &err) == OK);
    STR(tigetstr("dch1"), "\033[P");
    STR(tigetstr("ri"), "\033M$<5>");
    CHECK(tigetflag("mir") && tigetflag("xon"));

    /* linux: escaped commas in acsc, no cols */
    CHECK(setupterm("linux", -1, &err) == OK);
    CHECK(strchr(tigetstr("acsc"), ',') != NULL);
    CHECK(tigetnum("cols") == -1);

    /* dumb: no cursor addressing; an unknown terminal */
    CHECK(setupterm("dumb", -1, &err) == OK && tigetstr("cup") == NULL);
    CHECK(setupterm("nosuch-terminal", -1, &err) == ERR && err == 0);

    /* $LINES and $COLUMNS win over the entry */
    setenv("LINES", "40", 1);
    setenv("COLUMNS", "132", 1);
    CHECK(setupterm("xterm", -1, &err) == OK);
    CHECK(tigetnum("lines") == 40 && tigetnum("cols") == 132);
    unsetenv("LINES");
    unsetenv("COLUMNS");

    /* no database: the built-in entry, dumb stays dumb */
    setenv("TERMINFO", "/nonexistent/terminfo", 1);
    CHECK(setupterm("whatever", -1, &err) == OK && err == 1);
    STR(tparm(tigetstr("cup"), 2L, 3L), "\033[3;4H");
    CHECK(setupterm("dumb", -1, &err) == OK && tigetstr("cup") == NULL);
    setenv("TERMINFO", "user/etc/terminfo", 1);

    /* the parameter language */
    STR(tparm("%p1%d+%p2%d=%p1%p2%+%d", 3L, 4L), "3+4=7");
    STR(tparm("%p1%{10}%*%p2%-%d", 5L, 8L), "42");
    STR(tparm("%p1%{7}%/%d,%p1%{7}%m%d", 30L), "4,2");
    STR(tparm("%p1%02d|%p1%3d|%p1%:-3d|%p1%x|%p1%X|%p1%o", 10L), "10| 10|10 |a|A|12");
    STR(tparm("%p1%c%'x'%c%%", 65L), "Ax%");
    STR(tparm("%p1%s:%p1%l%d", (long)"abc"), "abc:3");
    STR(tparm("%p1%Pa%ga%ga%+%d", 21L), "42");
    STR(tparm("%p1%PZ", 0L), "");
    STR(tparm("%gZ%d", 0L), "0");
    STR(tparm("%i%p1%d;%p2%d", 0L, 0L), "1;1");
    STR(tparm("%?%p1%t yes%e no%;", 1L), " yes");
    STR(tparm("%?%p1%t yes%e no%;", 0L), " no");
    STR(tparm("%?%p1%{1}%=%tone%e%p1%{2}%=%ttwo%eother%;", 2L), "two");
    STR(tparm("%?%p1%{8}%<%t%p1%d%e%?%p1%{16}%<%tbright%ebig%;%;", 12L), "bright");
    STR(tparm("%p1%p2%&%d %p1%p2%|%d %p1%p2%^%d", 12L, 10L), "8 14 6");
    STR(tparm("%p1%p2%>%d%p1%p2%<%d%p1%!%d", 3L, 2L), "100");
    STR(tparm("%p1%p2%A%d%p1%p2%O%d", 0L, 5L), "01");

    /* termcap */
    CHECK(tgetent(NULL, "xterm") == 1);
    CHECK(tgetnum("co") == 80 && tgetflag("am"));
    STR(tgoto(tgetstr("cm", NULL), 9, 4), "\033[5;10H");
    char area[64], *ap = area;
    char *cl = tgetstr("cl", &ap);
    CHECK(cl == area && ap == area + strlen("\033[H\033[2J") + 1);
    STR(cl, "\033[H\033[2J");
    STR(tgetstr("ku", NULL), "\033OA");
    CHECK(tgetent(NULL, "nosuch-terminal") == 0);

    printf("terminfo: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
