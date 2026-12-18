/*
 * The line discipline, driven through a pty: what the master writes is typed
 * on the slave (tty_input_on), the slave is read with tty_read, and the echo
 * comes back on the master. Reads are non-blocking, so "not readable yet" is
 * -EAGAIN. The test thread has no process, so job control and the signals
 * the special characters make do nothing.
 */
#include <fs.h>
#include <kstring.h>
#include <ktest.h>
#include <uapi/errno.h>
#include <uapi/fs.h>
#include <uapi/termios.h>

struct tp {
    struct file m, s;           /* the master, and the slave (not opened: no ctty) */
};

static bool tp_open(struct tp *p)
{
    memset(p, 0, sizeof(*p));
    if (ptmx_ops.open(&p->m))
        return false;
    p->m.flags = O_NONBLOCK;
    p->s.priv = p->m.priv;
    p->s.flags = O_NONBLOCK;
    return true;
}

static void tp_close(struct tp *p) { ptmx_ops.close(&p->m); }

static void type(struct tp *p, const char *s, size_t n) { ptmx_ops.write(&p->m, s, n, false); }
static void types(struct tp *p, const char *s) { type(p, s, strlen(s)); }

/* One read of the slave, as a string ("" for end of file; "EAGAIN" if nothing is readable). */
static const char *rd(struct tp *p)
{
    static char buf[300];
    long n = pts_ops.read(&p->s, buf, sizeof(buf) - 1, false);
    if (n == -EAGAIN)
        return "EAGAIN";
    if (n < 0)
        return "error";
    buf[n] = 0;
    return buf;
}

/* All the echo so far. */
static const char *echo(struct tp *p)
{
    static char buf[600];
    long n, got = 0;
    while (got < (long)sizeof(buf) - 1 &&
           (n = ptmx_ops.read(&p->m, buf + got, sizeof(buf) - 1 - got, false)) > 0)
        got += n;
    buf[got] = 0;
    return buf;
}

static void lflag(struct tp *p, tcflag_t on, tcflag_t off)
{
    struct termios t;
    tty_get_modes(p->m.priv, &t);
    t.c_lflag = (t.c_lflag | on) & ~off;
    tty_set_modes(p->m.priv, &t, false);
}

KTEST(tty_canonical_editing_erase_kill_and_word_erase)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    types(&p, "helo\x7flo wor\x17world\n");         /* DEL, ^W */
    KT_EXPECT_STREQ(rd(&p), "hello world\n");
    types(&p, "junk\x15ok\n");                      /* ^U */
    KT_EXPECT_STREQ(rd(&p), "ok\n");
    types(&p, "ab\bc\n");                           /* backspace erases too */
    KT_EXPECT_STREQ(rd(&p), "ac\n");
    types(&p, "\x7f\x15\x17x\n");                   /* editing an empty line: nothing */
    KT_EXPECT_STREQ(rd(&p), "x\n");
    types(&p, "a \t\x17\x17" "b\n");                /* ^W takes blanks, then a word */
    KT_EXPECT_STREQ(rd(&p), "b\n");
    types(&p, "\x16\x7f\x16\x15\n");                /* ^V quotes DEL and ^U */
    KT_EXPECT_STREQ(rd(&p), "\x7f\x15\n");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    tp_close(&p);
}

KTEST(tty_reads_return_one_line_and_wait_for_a_whole_one)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    types(&p, "partial");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");              /* no delimiter yet */
    types(&p, " line\rtwo\n");                      /* ICRNL: CR ends a line */
    KT_EXPECT_STREQ(rd(&p), "partial line\n");
    KT_EXPECT_STREQ(rd(&p), "two\n");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    tp_close(&p);
}

KTEST(tty_eof_ends_a_read_and_alone_means_end_of_file)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    types(&p, "abc\x04");                           /* ^D after text: the text, no newline */
    KT_EXPECT_STREQ(rd(&p), "abc");
    types(&p, "\x04");                              /* at the start of a line: end of file */
    KT_EXPECT_STREQ(rd(&p), "");
    types(&p, "x\x04\x04y\n");                      /* ^D ^D: "x", end of file, then a line */
    KT_EXPECT_STREQ(rd(&p), "x");
    KT_EXPECT_STREQ(rd(&p), "");
    KT_EXPECT_STREQ(rd(&p), "y\n");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    tp_close(&p);
}

KTEST(tty_mode_switches_hand_over_partial_lines_and_drop_eof_markers)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    types(&p, "done\x04" "half");                   /* a line ended by ^D, and a partial one */
    lflag(&p, 0, ICANON);
    KT_EXPECT_STREQ(rd(&p), "donehalf");            /* raw: the marker vanishes, the line is handed over */
    types(&p, "x\x7f\x15");                         /* raw: no editing */
    KT_EXPECT_STREQ(rd(&p), "x\x7f\x15");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    types(&p, "raw");
    lflag(&p, ICANON, 0);                           /* back: queued raw text waits for a delimiter */
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    types(&p, "\x7fmore\n");                        /* (an erase can't reach queued text) */
    KT_EXPECT_STREQ(rd(&p), "rawmore\n");
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    tp_close(&p);
}

KTEST(tty_echo_erases_and_shows_control_characters)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    types(&p, "ab\x7f\n");
    KT_EXPECT_STREQ(echo(&p), "ab\b \b\r\n");      /* ECHOE erases; ONLCR */
    rd(&p);
    types(&p, "x\x01\x7f\x7f\n");                   /* ^A shows as two columns; erasing it takes both */
    KT_EXPECT_STREQ(echo(&p), "x^A\b \b\b \b\b \b\r\n");
    rd(&p);
    types(&p, "\tq\x7f\x7f\n");                     /* a tab is erased by moving back */
    KT_EXPECT_STREQ(echo(&p), "\tq\b \b" "\b\b\b\b\b\b\b\b" "\r\n");
    rd(&p);
    types(&p, "abc\x03");                           /* ISIG: echoed, the line thrown away */
    KT_EXPECT_STREQ(echo(&p), "abc^C\r\n");
    types(&p, "d\n");
    KT_EXPECT_STREQ(rd(&p), "d\n");
    echo(&p);
    lflag(&p, 0, ECHO);
    types(&p, "secret\n");
    KT_EXPECT_STREQ(echo(&p), "");
    KT_EXPECT_STREQ(rd(&p), "secret\n");
    tp_close(&p);
}

KTEST(tty_long_lines_are_cut_at_the_line_limit)
{
    struct tp p;
    KT_ASSERT(tp_open(&p));
    lflag(&p, 0, ECHO);
    static char line[1100];
    memset(line, 'a', sizeof(line));
    type(&p, line, sizeof(line));                   /* 77 past the 1023-byte limit */
    types(&p, "\n");
    long total = 0, n;
    char buf[256];
    bool newline = false;
    while ((n = pts_ops.read(&p.s, buf, sizeof(buf), false)) > 0) {
        total += n;
        if (buf[n - 1] == '\n') {
            newline = true;
            break;
        }
    }
    KT_EXPECT_EQ(total, 1024);                      /* 1023 characters and the newline */
    KT_EXPECT(newline);
    KT_EXPECT_STREQ(rd(&p), "EAGAIN");
    types(&p, "short\n");                           /* and the next line is whole */
    KT_EXPECT_STREQ(rd(&p), "short\n");
    tp_close(&p);
}
