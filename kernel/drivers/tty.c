/*
 * TTY: the line discipline for the console and the pseudo-terminals, plus
 * job control.
 *
 * Input (from the UART interrupt), in the order POSIX gives:
 *   - ISTRIP; IGNCR, ICRNL and INLCR translate or drop CR and NL.
 *   - IXON: VSTOP (^S) stops output and VSTART (^Q) restarts it (IXANY: any
 *     character restarts it); writers wait while it is stopped.
 *   - ISIG: VINTR (^C) SIGINT, VQUIT (^\) SIGQUIT and VSUSP (^Z) SIGTSTP go to
 *     the foreground process group, flushing the input unless NOFLSH.
 *   - IEXTEN: VLNEXT (^V) takes the next character literally, VDISCARD (^O)
 *     toggles FLUSHO (output thrown away until another ^O or any other key),
 *     VREPRINT (^R) retypes the line.
 *   - ICANON: a line is edited (VERASE, VKILL, VWERASE; a UTF-8 character as
 *     one with IUTF8) and becomes readable at NL, VEOL or VEOL2; VEOF ends it
 *     without a delimiter (on an empty line, a read of 0: end of file). A full
 *     line rings the bell (IMAXBEL). Without ICANON, VMIN and VTIME decide when
 *     a read returns (the four POSIX cases).
 *   - ECHO echoes (ECHOCTL: control characters as ^X; ECHOE: erase on screen,
 *     tabs and wide control characters included; ECHOKE or ECHOK for the kill
 *     character; ECHONL: NL even without ECHO).
 *
 * Output (writes and echoes) with OPOST: ONLCR, OCRNL, ONOCR, ONLRET, OLCUC
 * and TAB3 (tabs as spaces). The column is tracked for those and for erasing.
 * TOSTOP stops a background writer with SIGTTOU; changing the modes from the
 * background always does (unless SIGTTOU is ignored or blocked).
 *
 * The size: TIOCSWINSZ records it and sends SIGWINCH to the foreground group
 * when it changes. A serial line has no other way to learn it, so the input
 * is watched for a terminal's size report, `ESC [ 8 ; rows ; cols t` (xterm's
 * answer to `ESC [ 18 t`, which tty_query_size() sends at boot, and what
 * `make run`'s wrapper sends when the Mac's window is resized): it is taken
 * out of the input and works like TIOCSWINSZ. To recognise it without
 * delaying a lone ESC key, a partial report is held back only once it is
 * past `ESC [ 8 ;`, which no key sends; shorter prefixes left at the end of
 * a burst of input are passed on at once (tty_input_end).
 *
 * Job control: the tty belongs to a session (its controlling terminal) and
 * has a foreground process group. A read from a background group stops it
 * with SIGTTIN; tcsetpgrp changes the foreground.
 *
 * Speed, character size, parity and the delays are kept and reported but
 * change nothing: the line is QEMU's virtual UART.
 *
 * Pseudo-terminals (at the end): opening /dev/ptmx gives the master side of a
 * free pair; its slave, /dev/ttypN, is a tty like the console whose output
 * goes to a buffer the master reads, and what the master writes is the
 * slave's input. Size reports are only looked for on the console (a pty's
 * master sets the size with TIOCSWINSZ).
 *
 * Debugging: `tty` in the monitor and /proc/tty show the termios flags, the
 * size, the foreground group and session, the line being edited and queued
 * input.
 */
#define LOG_SUBSYS SUBSYS_DRV
#include <console.h>
#include <debug.h>
#include <fmt.h>
#include <fs.h>
#include <kstring.h>
#include <printk.h>
#include <proc.h>
#include <riscv.h>
#include <sched.h>
#include <spinlock.h>
#include <trace.h>
#include <uapi/errno.h>
#include <uapi/net.h>
#include <uapi/termios.h>

#define LINE_MAX  1023
#define QUEUE     2048

/* Queue entries: a character, or one of these. */
#define Q_EOF   0x100           /* end of a line committed with VEOF (no character) */
#define Q_DELIM 0x200           /* with a character: VEOL or VEOL2, which ends a line */

struct pty;

struct tty {
    spinlock_t lock;
    struct termios t;
    char line[LINE_MAX + 1];
    int line_len;
    /*
     * Readable input. `delims` counts the entries that end a canonical read
     * ('\n', Q_EOF and Q_DELIM characters) and is kept exact by every push
     * and pop in either mode, so switching between raw and canonical mode (a
     * line editor does it for every command) never leaves stale counts.
     */
    u16 q[QUEUE];
    u32 qhead, qtail;
    int delims;
    struct waitqueue rwait;     /* readers */
    struct waitqueue owait;     /* writers waiting for ^Q */
    int sid, pgrp;
    struct winsize ws;
    bool stopped;               /* output stopped by VSTOP */
    bool lnext;                 /* the next character is literal */
    int column;                 /* where output has left the cursor */
    int canon_column;           /* the column where the line being edited starts */
    char rep[16];               /* a size report being recognised */
    int rep_len;
    u64 in, out, dropped, sigs, resizes;
    struct pty *pty;            /* a pty's slave side; NULL: the console */
    bool hungup;                /* the pty's master was closed */
};

#define NPTY_BUF 4096           /* a pty's output, waiting for the master to read it */

struct pty {
    struct tty tty;
    int n;                      /* /dev/ttypN */
    bool used, master, locked;
    u16 uid, gid, mode;         /* the slave's owner: the opener of /dev/ptmx (chown moves it) */
    int slaves;                 /* open files on the slave side */
    bool slave_opened;          /* (the master reads EIO once the last is closed) */
    u8 out[NPTY_BUF];
    u32 ohead, otail;
    struct waitqueue mread;     /* master readers: output to read */
    struct waitqueue mwrite;    /* master writers: room in the slave's input */
    struct waitqueue swrite;    /* slave writers: room in out[] */
};

static struct pty ptys[NPTY];
static spinlock_t pty_lock = SPINLOCK_INIT("pty");

static u32 pty_room(struct pty *pt) { return NPTY_BUF - (pt->ohead - pt->otail); }

/* Output bytes, processed already: to the UART, or to a pty's buffer (what
   does not fit is dropped; writers wait for room first). Under tty->lock. */
static void tty_emit(struct tty *tty, const char *s, int n)
{
    struct pty *pt = tty->pty;
    if (!pt) {
        console_write_raw_locked(s, n);
        return;
    }
    if (!pt->master)
        return;
    for (int i = 0; i < n; i++) {
        if (!pty_room(pt)) {
            tty->dropped += n - i;
            break;
        }
        pt->out[pt->ohead++ % NPTY_BUF] = (u8)s[i];
    }
}

/* After output to a pty (outside the lock): wake its master's readers. */
static void tty_kick(struct tty *tty)
{
    if (tty->pty)
        wake_up(&tty->pty->mread);
}

/* The tty an open file is on: the console unless it is a pty's slave or
   /dev/tty (whose open records the tty in f->priv). */
static struct tty console_tty;

static struct tty *ftty(struct file *f)
{
    return f && f->priv ? (struct tty *)f->priv : &console_tty;
}

static struct tty console_tty = {
    .lock = SPINLOCK_INIT("tty"),
    .rwait = WAITQUEUE_INIT(console_tty.rwait, "tty-read"),
    .owait = WAITQUEUE_INIT(console_tty.owait, "tty-stopped"),
    .ws = { 24, 80, 0, 0 },
};

/* The modes `stty sane` restores (and the console starts with). */
static void tty_defaults(struct tty *tty)
{
    struct termios *t = &tty->t;
    memset(t, 0, sizeof(*t));
    t->c_iflag = BRKINT | ICRNL | IXON | IMAXBEL | IUTF8;
    t->c_oflag = OPOST | ONLCR;
    t->c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
    t->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    t->c_cc[VINTR] = 3;         /* ^C */
    t->c_cc[VQUIT] = 0x1c;      /* ^\ */
    t->c_cc[VERASE] = 0x7f;     /* DEL */
    t->c_cc[VKILL] = 0x15;      /* ^U */
    t->c_cc[VEOF] = 4;          /* ^D */
    t->c_cc[VTIME] = 0;
    t->c_cc[VMIN] = 1;
    t->c_cc[VSTART] = 0x11;     /* ^Q */
    t->c_cc[VSTOP] = 0x13;      /* ^S */
    t->c_cc[VSUSP] = 0x1a;      /* ^Z */
    t->c_cc[VREPRINT] = 0x12;   /* ^R */
    t->c_cc[VDISCARD] = 0x0f;   /* ^O */
    t->c_cc[VWERASE] = 0x17;    /* ^W */
    t->c_cc[VLNEXT] = 0x16;     /* ^V */
}

void pty_init(void);

void tty_init(void)
{
    tty_defaults(&console_tty);
    pty_init();
}

struct tty *tty_console(void) { return &console_tty; }
int tty_fg_pgrp(struct tty *tty) { return tty ? tty->pgrp : -1; }

/* Is C the (enabled) control character I? */
static bool is_cc(struct tty *tty, int i, char c)
{
    cc_t v = tty->t.c_cc[i];
    return v != _POSIX_VDISABLE && (cc_t)c == v;
}

/* ---- output processing ---- */

/* Append C, processed as c_oflag says, to OUT (room for 8 + a tab's spaces). */
static int opost(struct tty *tty, char c, char *out)
{
    tcflag_t o = tty->t.c_oflag;
    int n = 0;
    if (!(o & OPOST)) {
        out[n++] = c;
    } else if (c == '\n') {
        if (o & ONLCR) {
            out[n++] = '\r';
            tty->column = 0;
        } else if (o & ONLRET) {
            tty->column = 0;
        }
        out[n++] = '\n';
        return n;
    } else if (c == '\r') {
        if ((o & ONOCR) && tty->column == 0)
            return 0;
        if (o & OCRNL) {
            out[n++] = '\n';
            if (o & ONLRET)
                tty->column = 0;
            return n;
        }
        out[n++] = '\r';
        tty->column = 0;
        return n;
    } else if (c == '\t') {
        int to = (tty->column / 8 + 1) * 8;
        if ((o & TABDLY) == TAB3) {
            while (tty->column < to) {
                out[n++] = ' ';
                tty->column++;
            }
        } else {
            out[n++] = '\t';
            tty->column = to;
        }
        return n;
    } else {
        out[n++] = (o & OLCUC) && c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
    }
    /* the column, for what was not handled above */
    unsigned char u = (unsigned char)c;
    if (u == '\b') {
        if (tty->column > 0)
            tty->column--;
    } else if (u == '\r') {
        tty->column = 0;
    } else if (u >= 0x20 && u != 0x7f && (u & 0xc0) != 0x80) {
        tty->column++;
    }
    return n;
}

/* Echo bytes: processed for output and sent (FLUSHO throws them away). */
static void echo_out(struct tty *tty, const char *s, int len)
{
    if (tty->t.c_lflag & FLUSHO)
        return;
    char buf[128];
    int n = 0;
    for (int i = 0; i < len; i++) {
        if (n > (int)sizeof(buf) - 16) {
            tty_emit(tty, buf, n);
            n = 0;
        }
        n += opost(tty, s[i], buf + n);
    }
    if (n)
        tty_emit(tty, buf, n);
}

static void echo_str(struct tty *tty, const char *s) { echo_out(tty, s, (int)strlen(s)); }

/* Echo one input character as ECHO and ECHOCTL say. */
static void echo_char(struct tty *tty, char c)
{
    tcflag_t l = tty->t.c_lflag;
    if (!(l & ECHO)) {
        if (c == '\n' && (l & ECHONL))
            echo_out(tty, "\n", 1);
        return;
    }
    unsigned char u = (unsigned char)c;
    if ((l & ECHOCTL) && (u < 0x20 || u == 0x7f) && c != '\n' && c != '\t') {
        char s[2] = { '^', (char)(u == 0x7f ? '?' : u + '@') };
        echo_out(tty, s, 2);
    } else {
        echo_out(tty, &c, 1);
    }
}

/* ---- the line being edited ---- */

/* The width C took when echoed, starting at column COL. */
static int echo_width(struct tty *tty, unsigned char c, int col)
{
    if (c == '\t')
        return (col / 8 + 1) * 8 - col;
    if (c < 0x20 || c == 0x7f)
        return (tty->t.c_lflag & ECHOCTL) ? 2 : 0;
    return (c & 0xc0) == 0x80 ? 0 : 1;
}

/* Take the last character (all its UTF-8 bytes with IUTF8) off the line,
   erasing it on the screen with ECHO and ECHOE. */
static void erase_one(struct tty *tty)
{
    if (!tty->line_len)
        return;
    int end = tty->line_len, start = end - 1;
    if (tty->t.c_iflag & IUTF8)
        while (start > 0 && ((unsigned char)tty->line[start] & 0xc0) == 0x80)
            start--;
    tcflag_t l = tty->t.c_lflag;
    if ((l & ECHO) && (l & ECHOE)) {
        /* replay the line from its first column to find the character's width */
        int col = tty->canon_column;
        for (int i = 0; i < start; i++)
            col += echo_width(tty, (unsigned char)tty->line[i], col);
        int w = 0;
        for (int i = start; i < end; i++)
            w += echo_width(tty, (unsigned char)tty->line[i], col + w);
        bool tab = tty->line[start] == '\t';
        while (w-- > 0)
            echo_str(tty, tab ? "\b" : "\b \b");
    } else if (l & ECHO) {
        echo_char(tty, tty->t.c_cc[VERASE]);
    }
    tty->line_len = start;
}

static void kill_line(struct tty *tty)
{
    tcflag_t l = tty->t.c_lflag;
    if ((l & ECHO) && (l & ECHOE) && (l & ECHOKE)) {
        while (tty->line_len)
            erase_one(tty);
        return;
    }
    tty->line_len = 0;
    if (l & ECHO) {
        echo_char(tty, tty->t.c_cc[VKILL]);
        if (l & ECHOK)
            echo_out(tty, "\n", 1);
    }
}

static void word_erase(struct tty *tty)
{
    while (tty->line_len && (tty->line[tty->line_len - 1] == ' ' || tty->line[tty->line_len - 1] == '\t'))
        erase_one(tty);
    while (tty->line_len && tty->line[tty->line_len - 1] != ' ' && tty->line[tty->line_len - 1] != '\t')
        erase_one(tty);
}

static void reprint(struct tty *tty)
{
    if (!(tty->t.c_lflag & ECHO))
        return;
    echo_char(tty, tty->t.c_cc[VREPRINT]);
    echo_out(tty, "\n", 1);
    tty->canon_column = tty->column;
    for (int i = 0; i < tty->line_len; i++)
        echo_char(tty, tty->line[i]);
}

/* ---- the input queue ---- */

static u32 q_room(struct tty *tty)
{
    return QUEUE - (tty->qhead - tty->qtail);
}

static bool is_delim(u16 e)
{
    return e == '\n' || e == Q_EOF || (e & Q_DELIM);
}

static void q_push(struct tty *tty, u16 e)
{
    if (!q_room(tty)) {
        tty->dropped++;
        return;
    }
    tty->q[tty->qhead++ % QUEUE] = e;
    tty->delims += is_delim(e);
}

static u16 q_pop(struct tty *tty)
{
    u16 e = tty->q[tty->qtail++ % QUEUE];
    tty->delims -= is_delim(e);
    return e;
}

static void flush_input(struct tty *tty)
{
    tty->line_len = 0;
    tty->qhead = tty->qtail;
    tty->delims = 0;
    tty->lnext = false;
}

/* A finished line: all of it (with its delimiter) or, if it can't fit, none. */
static void commit_line(struct tty *tty, u16 delim)
{
    if (q_room(tty) < (u32)tty->line_len + 1) {
        tty->dropped += (u64)tty->line_len + 1;
        tty->line_len = 0;
        return;
    }
    for (int i = 0; i < tty->line_len; i++)
        q_push(tty, (u8)tty->line[i]);
    q_push(tty, delim);
    tty->line_len = 0;
}

/* Add C to the line being edited (the bell if it is full). */
static void line_add(struct tty *tty, char c)
{
    if (tty->line_len >= LINE_MAX) {
        tty->dropped++;
        if (tty->t.c_iflag & IMAXBEL)
            echo_out(tty, "\a", 1);
        return;
    }
    if (!tty->line_len)
        tty->canon_column = tty->column;
    tty->line[tty->line_len++] = c;
    echo_char(tty, c);
}

/* ---- the size ---- */

/* Set the size (from TIOCSWINSZ or a report); SIGWINCH if it changed. Returns
   the process group to signal, or 0. Called with the lock held. */
static int set_size(struct tty *tty, const struct winsize *ws)
{
    if (!ws->ws_row || !ws->ws_col)
        return 0;
    bool changed = ws->ws_row != tty->ws.ws_row || ws->ws_col != tty->ws.ws_col ||
                   ws->ws_xpixel != tty->ws.ws_xpixel || ws->ws_ypixel != tty->ws.ws_ypixel;
    tty->ws = *ws;
    if (!changed)
        return 0;
    tty->resizes++;
    return tty->pgrp;
}

/* A complete report "ESC [ 8 ; ROWS ; COLS t" in rep[]? Apply it. */
static int apply_report(struct tty *tty)
{
    unsigned v[2] = { 0, 0 };
    int k = 0;
    for (int i = 4; i < tty->rep_len - 1; i++) {
        if (tty->rep[i] == ';')
            k++;
        else
            v[k] = v[k] * 10 + (unsigned)(tty->rep[i] - '0');
    }
    struct winsize ws = { (u16)v[0], (u16)v[1], tty->ws.ws_xpixel, tty->ws.ws_ypixel };
    tty->rep_len = 0;
    return set_size(tty, &ws);
}

/*
 * Does C continue a size report? 1: yes (keep it), 2: the report is complete,
 * 0: no (what was kept is ordinary input after all).
 */
static int report_step(struct tty *tty, char c)
{
    int n = tty->rep_len;
    static const char head[] = "\033[8;";
    if (n < 4) {
        if (c != head[n])
            return 0;
    } else {
        int semis = 0, digits = 0;      /* digits since the last ';' */
        for (int i = 4; i < n; i++) {
            if (tty->rep[i] == ';') {
                semis++;
                digits = 0;
            } else {
                digits++;
            }
        }
        if (c >= '0' && c <= '9') {
            if (digits >= 4)
                return 0;
        } else if (c == ';') {
            if (semis || !digits)
                return 0;
        } else if (c == 't') {
            if (semis != 1 || !digits)
                return 0;
        } else {
            return 0;
        }
    }
    tty->rep[tty->rep_len++] = c;
    return c == 't' ? 2 : 1;
}

/* ---- input ---- */

/* Background process group touching the terminal? Stop it with SIG (SIGTTIN
   for reads, SIGTTOU for writes and mode changes) unless it ignores or
   blocks the signal (then reads fail with EIO and the rest go ahead). */
static long job_control(struct tty *tty, int sig)
{
    struct proc *p = current_proc();
    if (!p || p->ctty != tty || !tty->pgrp || p->pgid == tty->pgrp)
        return 0;
    if (p->sigactions[sig].handler == (uintptr_t)SIG_IGN || (p->sig_blocked & SIGBIT(sig)))
        return sig == SIGTTIN ? -EIO : 0;
    signal_send_pgrp(p->pgid, sig, p->pid);
    return -ERESTARTSYS;
}

/* One character after the size-report check; returns a signal to send. */
static int process_char(struct tty *tty, char c)
{
    struct termios *t = &tty->t;

    if (t->c_iflag & ISTRIP)
        c &= 0x7f;

    /* Output thrown away by VDISCARD comes back with the next other key
     * typed (as in System V), not only with a second VDISCARD: otherwise a
     * stray ^O silences the terminal, prompts included, for good. */
    if ((t->c_lflag & FLUSHO) && !((t->c_lflag & IEXTEN) && is_cc(tty, VDISCARD, c)))
        t->c_lflag &= ~FLUSHO;

    if (tty->lnext) {                   /* after VLNEXT: just the character */
        tty->lnext = false;
        if ((t->c_lflag & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL) && (t->c_lflag & ICANON))
            echo_str(tty, "\b");        /* over the ^ shown for VLNEXT */
        if (t->c_lflag & ICANON)
            line_add(tty, c);
        else {
            q_push(tty, (u8)c);
            echo_char(tty, c);
        }
        return 0;
    }

    if (c == '\r') {
        if (t->c_iflag & IGNCR)
            return 0;
        if (t->c_iflag & ICRNL)
            c = '\n';
    } else if (c == '\n' && (t->c_iflag & INLCR)) {
        c = '\r';
    }

    if (t->c_iflag & IXON) {
        if (is_cc(tty, VSTOP, c) && is_cc(tty, VSTART, c)) {
            tty->stopped = !tty->stopped;
            if (!tty->stopped)
                wake_up(&tty->owait);
            return 0;
        }
        if (is_cc(tty, VSTOP, c)) {
            tty->stopped = true;
            return 0;
        }
        if (is_cc(tty, VSTART, c)) {
            tty->stopped = false;
            wake_up(&tty->owait);
            return 0;
        }
        if (tty->stopped && (t->c_iflag & IXANY)) {
            tty->stopped = false;
            wake_up(&tty->owait);
        }
    }

    if (t->c_lflag & ISIG) {
        int sig = is_cc(tty, VINTR, c) ? SIGINT : is_cc(tty, VQUIT, c) ? SIGQUIT
                : is_cc(tty, VSUSP, c) ? SIGTSTP : 0;
        if (sig) {
            if (!(t->c_lflag & NOFLSH))
                flush_input(tty);
            if (tty->stopped) {         /* (a signal character restarts output) */
                tty->stopped = false;
                wake_up(&tty->owait);
            }
            echo_char(tty, c);
            if (t->c_lflag & ECHO)
                echo_out(tty, "\n", 1);
            return sig;
        }
    }

    if (t->c_lflag & IEXTEN) {
        if (is_cc(tty, VLNEXT, c)) {
            tty->lnext = true;
            if ((t->c_lflag & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL) && (t->c_lflag & ICANON))
                echo_str(tty, "^");
            return 0;
        }
        if (is_cc(tty, VDISCARD, c)) {
            t->c_lflag ^= FLUSHO;
            return 0;
        }
    }

    if (t->c_lflag & ICANON) {
        if (is_cc(tty, VERASE, c) || c == '\b') {
            erase_one(tty);
        } else if (is_cc(tty, VKILL, c)) {
            kill_line(tty);
        } else if ((t->c_lflag & IEXTEN) && is_cc(tty, VWERASE, c)) {
            word_erase(tty);
        } else if ((t->c_lflag & IEXTEN) && is_cc(tty, VREPRINT, c)) {
            reprint(tty);
        } else if (is_cc(tty, VEOF, c)) {
            commit_line(tty, Q_EOF);
        } else if (c == '\n') {
            echo_char(tty, c);
            commit_line(tty, '\n');
        } else if (is_cc(tty, VEOL, c) || is_cc(tty, VEOL2, c)) {
            echo_char(tty, c);
            commit_line(tty, (u16)(Q_DELIM | (u8)c));
        } else {
            line_add(tty, c);
        }
    } else {
        q_push(tty, (u8)c);
        echo_char(tty, c);
    }
    return 0;
}

/* Send the signals input produced (outside the lock). */
static void after_input(struct tty *tty, int sig, int sigpgrp, int winch)
{
    if (sig) {
        STAT_ADD(tty->sigs, 1);
        trace(tty_signal, sig, sigpgrp, 0);
        if (sigpgrp)
            signal_send_pgrp(sigpgrp, sig, 0);
    }
    if (winch)
        signal_send_pgrp(winch, SIGWINCH, 0);
    wake_up(&tty->rwait);
    tty_kick(tty);
}

/* Run the kept characters rep[0..n) through as ordinary input. */
static int release_report(struct tty *tty)
{
    char kept[sizeof(tty->rep)];
    int n = tty->rep_len, sig = 0;
    memcpy(kept, tty->rep, n);
    tty->rep_len = 0;
    for (int i = 0; i < n; i++) {
        int s = process_char(tty, kept[i]);
        if (s)
            sig = s;
    }
    return sig;
}

/* One input character: from the UART interrupt, or a pty's master. */
static void tty_input_on(struct tty *tty, char c)
{
    int sig = 0, winch = 0, sigpgrp = 0;

    unsigned long flags = spin_lock_irqsave(&tty->lock);
    tty->in++;
    if (!tty->pty && !tty->lnext && (tty->rep_len || c == '\033')) {
        int r = report_step(tty, c);
        if (r == 2)
            winch = apply_report(tty);
        if (r)
            goto out;
        sig = release_report(tty);   /* not a report after all */
        if (c == '\033' && report_step(tty, c))
            goto out;                   /* (an ESC starts the next one) */
    }
    int s = process_char(tty, c);
    if (s)
        sig = s;
out:
    sigpgrp = tty->pgrp;
    spin_unlock_irqrestore(&tty->lock, flags);
    after_input(tty, sig, sigpgrp, winch);
}

void tty_input(char c) { tty_input_on(&console_tty, c); }

/* The end of a burst: a kept prefix short enough to be a key (ESC, ESC [,
   ESC [ 8) goes on as input now, so the ESC key is never delayed. */
void tty_input_end(void)
{
    struct tty *tty = &console_tty;
    int sig = 0, sigpgrp = 0;
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    if (tty->rep_len && tty->rep_len < 4)
        sig = release_report(tty);
    sigpgrp = tty->pgrp;
    spin_unlock_irqrestore(&tty->lock, flags);
    if (sig || tty->qhead != tty->qtail)
        after_input(tty, sig, sigpgrp, 0);
}

/* Ask the terminal for its size; its answer arrives as a report (above). */
void tty_query_size(void)
{
    const char *term = cmdline_get("term");
    if (term && !strcmp(term, "dumb"))
        return;
    console_write_raw_locked("\033[18t", 5);
}

/* ---- reading ---- */

static u32 queued(struct tty *tty)
{
    return tty->qhead - tty->qtail;
}

static bool readable(struct tty *tty)
{
    if (tty->hungup)
        return true;
    if (tty->t.c_lflag & ICANON)
        return tty->delims > 0;
    return tty->qhead != tty->qtail;
}

static long tty_read(struct file *f, void *buf, size_t n, bool user)
{
    struct tty *tty = ftty(f);
    long r = job_control(tty, SIGTTIN);
    if (r)
        return r;
    if (!n)
        return 0;
    char tmp[256];
    n = MIN(n, sizeof(tmp));
    current->wait_what = "tty read";

    bool canon = tty->t.c_lflag & ICANON;
    if (canon || (f->flags & O_NONBLOCK)) {
        if (!readable(tty)) {
            if (f->flags & O_NONBLOCK)
                return -EAGAIN;
            if (wait_event_interruptible(&tty->rwait, readable(tty)))
                return -ERESTARTSYS;
        }
    } else {
        /* VMIN and VTIME: POSIX's four cases */
        u32 min = tty->t.c_cc[VMIN];
        u64 time = ms_to_rdtime((u64)tty->t.c_cc[VTIME] * 100);
        u32 want = MIN((u32)n, min ? min : 1);
        if (min == 0 && time == 0) {
            /* return at once, with whatever there is */
        } else if (min == 0) {
            /* up to TIME for any input */
            int w = wait_event_interruptible_until(&tty->rwait, readable(tty), rdtime() + time);
            if (w < 0)
                return -ERESTARTSYS;
        } else {
            if (wait_event_interruptible(&tty->rwait, readable(tty)))
                return -ERESTARTSYS;
            /* then MIN bytes, or (with TIME) until TIME passes without one */
            while (queued(tty) < want) {
                u32 had = queued(tty);
                int w = wait_event_interruptible_until(&tty->rwait, queued(tty) != had,
                                                       time ? rdtime() + time : 0);
                if (w)
                    break;              /* the timer (or a signal: return what we have) */
            }
        }
    }

    size_t got = 0;
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    canon = tty->t.c_lflag & ICANON;
    /*
     * Canonical: up to and including the next delimiter, or up to a VEOF
     * marker (consumed; nothing before it on the line means end of file).
     * Raw: whatever is queued; VEOF markers left from canonical input vanish.
     */
    while (got < n && tty->qtail != tty->qhead) {
        u16 e = q_pop(tty);
        if (e == Q_EOF) {
            if (canon)
                break;
            continue;
        }
        tmp[got++] = (char)(e & 0xff);
        if (canon && is_delim(e))
            break;
    }
    spin_unlock_irqrestore(&tty->lock, flags);
    if (tty->pty)
        wake_up(&tty->pty->mwrite);
    if (user ? copy_to_user((uintptr_t)buf, tmp, got) : (memcpy(buf, tmp, got), 0))
        return -EFAULT;
    return got;
}

/* ---- writing ---- */

static long tty_write(struct file *f, const void *buf, size_t n, bool user)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    if (tty->hungup)
        return -EIO;
    if (tty->t.c_lflag & TOSTOP) {
        long r = job_control(tty, SIGTTOU);
        if (r)
            return r;
    }
    char in[128], outb[128 * 8];
    size_t done = 0;
    while (done < n) {
        if (tty->stopped) {             /* ^S: wait for ^Q */
            current->wait_what = "tty stopped";
            if (wait_event_interruptible(&tty->owait, !tty->stopped))
                return done ? (long)done : -ERESTARTSYS;
        }
        if (pt && pty_room(pt) < sizeof(outb)) {   /* wait for the master to read */
            current->wait_what = "pty output";
            if (wait_event_interruptible(&pt->swrite, pty_room(pt) >= sizeof(outb) || tty->hungup))
                return done ? (long)done : -ERESTARTSYS;
            if (tty->hungup)
                return done ? (long)done : -EIO;
        }
        size_t c = MIN(n - done, sizeof(in));
        if (user ? copy_from_user(in, (uintptr_t)buf + done, c)
                 : (memcpy(in, (const u8 *)buf + done, c), 0))
            return done ? (long)done : -EFAULT;
        unsigned long flags = spin_lock_irqsave(&tty->lock);
        int m = 0;
        for (size_t i = 0; i < c; i++)
            m += opost(tty, in[i], outb + m);
        if (!(tty->t.c_lflag & FLUSHO)) {
            if (pt)
                tty_emit(tty, outb, m);
            else {
                spin_unlock_irqrestore(&tty->lock, flags);
                console_write_raw_locked(outb, m);
                flags = spin_lock_irqsave(&tty->lock);
            }
        }
        spin_unlock_irqrestore(&tty->lock, flags);
        tty_kick(tty);
        done += c;
    }
    STAT_ADD(tty->out, n);
    return n;
}

/* ---- ioctl ---- */

/* TCSETS: new modes (TCSETSF: discarding the input first). A partial line
   being edited goes to the queue when canonical mode is turned off. */
void tty_set_modes(struct tty *tty, const struct termios *t, bool flush)
{
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    if (flush)
        flush_input(tty);
    bool was_canon = tty->t.c_lflag & ICANON;
    tty->t = *t;
    if (was_canon && !(t->c_lflag & ICANON) && tty->line_len) {
        for (int i = 0; i < tty->line_len; i++)      /* hand over a partial line */
            q_push(tty, (u8)tty->line[i]);
        tty->line_len = 0;
    }
    if (!(t->c_iflag & IXON) && tty->stopped) {
        tty->stopped = false;
        wake_up(&tty->owait);
    }
    spin_unlock_irqrestore(&tty->lock, flags);
    wake_up(&tty->rwait);
}

void tty_get_modes(struct tty *tty, struct termios *t) { *t = tty->t; }

static long tty_ioctl(struct file *f, unsigned long req, uintptr_t arg)
{
    struct tty *tty = ftty(f);
    struct proc *p = current_proc();
    long r;
    switch (req) {
    case TCGETS:
        return copy_to_user(arg, &tty->t, sizeof(tty->t));
    case TCSETSF:
    case TCSETS:
    case TCSETSW: {
        struct termios t;
        if (copy_from_user(&t, arg, sizeof(t)))
            return -EFAULT;
        if ((r = job_control(tty, SIGTTOU)))
            return r;
        tty_set_modes(tty, &t, req == TCSETSF);
        return 0;
    }
    case TCSBRK:
        /* tcdrain (arg != 0) or a break (arg 0): output is never queued, so
           there is nothing to wait for, and a virtual line has no break */
        return 0;
    case TCXONC: {
        if ((r = job_control(tty, SIGTTOU)))
            return r;
        unsigned long flags = spin_lock_irqsave(&tty->lock);
        switch (arg) {
        case TCOOFF:
            tty->stopped = true;
            break;
        case TCOON:
            tty->stopped = false;
            break;
        case TCIOFF:
        case TCION: {
            char c = (char)tty->t.c_cc[arg == TCIOFF ? VSTOP : VSTART];
            if (c)
                tty_emit(tty, &c, 1);
            break;
        }
        default:
            spin_unlock_irqrestore(&tty->lock, flags);
            return -EINVAL;
        }
        spin_unlock_irqrestore(&tty->lock, flags);
        wake_up(&tty->owait);
        tty_kick(tty);
        return 0;
    }
    case TCFLSH: {
        if (arg > TCIOFLUSH)
            return -EINVAL;
        if ((r = job_control(tty, SIGTTOU)))
            return r;
        unsigned long flags = spin_lock_irqsave(&tty->lock);
        if (arg == TCIFLUSH || arg == TCIOFLUSH)
            flush_input(tty);
        spin_unlock_irqrestore(&tty->lock, flags);
        return 0;                       /* (output is never queued) */
    }
    case TIOCOUTQ: {
        int zero = 0;
        return copy_to_user(arg, &zero, sizeof(zero));
    }
    case TIOCSTI: {
        /* push a character into the input, as if typed: root only */
        char c;
        if (!p || p->euid != 0)
            return -EPERM;
        if (copy_from_user(&c, arg, 1))
            return -EFAULT;
        tty_input_on(tty, c);
        if (!tty->pty)
            tty_input_end();
        return 0;
    }
    case TIOCGPGRP:
        return copy_to_user(arg, &tty->pgrp, sizeof(int));
    case TIOCSPGRP: {
        int pgrp;
        if (copy_from_user(&pgrp, arg, sizeof(pgrp)))
            return -EFAULT;
        if (!p || p->ctty != tty || p->sid != tty->sid)
            return -ENOTTY;
        if (pgrp <= 0)
            return -EINVAL;
        int r = proc_pgrp_check(pgrp, p->sid);     /* a group of our own session */
        if (r)
            return r;
        tty->pgrp = pgrp;
        return 0;
    }
    case TIOCGSID:
        if (!p || p->ctty != tty)
            return -ENOTTY;
        return copy_to_user(arg, &tty->sid, sizeof(int));
    case TIOCSCTTY:
        /*
         * A session leader without a terminal takes one that is no other
         * live session's, unless root steals it (arg 1): its old session
         * loses it.
         */
        if (!p || p->sid != p->pid || (p->ctty && p->ctty != tty))
            return -EPERM;
        if (tty->sid && tty->sid != p->sid && proc_session_alive(tty->sid)) {
            if (p->euid != 0 || (uintptr_t)arg != 1)
                return -EPERM;
            proc_drop_ctty(tty, tty->sid);
        }
        p->ctty = tty;
        tty->sid = p->sid;
        tty->pgrp = p->pgid;
        return 0;
    case TIOCNOTTY:
        if (p && p->ctty == tty)
            p->ctty = NULL;
        return 0;
    case TIOCGWINSZ:
        return copy_to_user(arg, &tty->ws, sizeof(tty->ws));
    case TIOCSWINSZ: {
        struct winsize ws;
        if (copy_from_user(&ws, arg, sizeof(ws)))
            return -EFAULT;
        unsigned long flags = spin_lock_irqsave(&tty->lock);
        int winch = set_size(tty, &ws);
        spin_unlock_irqrestore(&tty->lock, flags);
        if (winch)
            signal_send_pgrp(winch, SIGWINCH, 0);
        return 0;
    }
    case FIONREAD: {
        unsigned long flags = spin_lock_irqsave(&tty->lock);
        int n = 0;                      /* the bytes a read could return */
        for (u32 i = tty->qtail; i != tty->qhead; i++)
            n += tty->q[i % QUEUE] != Q_EOF;
        spin_unlock_irqrestore(&tty->lock, flags);
        return copy_to_user(arg, &n, sizeof(n));
    }
    }
    return -ENOTTY;
}

/*
 * A session leader that controls the terminal is exiting (POSIX's
 * "controlling process"): its foreground group gets SIGHUP (and SIGCONT, so a
 * stopped job can die), the terminal no longer belongs to the session, and
 * no process of it keeps the terminal. A login's jobs end with the login.
 */
void tty_session_exit(struct proc *leader)
{
    struct tty *tty = leader->ctty;
    if (!tty || tty->sid != leader->sid)
        return;
    int pgrp = tty->pgrp;
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    tty->sid = 0;
    tty->pgrp = 0;
    spin_unlock_irqrestore(&tty->lock, flags);
    flags = spin_lock_irqsave(&proc_lock);
    struct proc *p;
    list_for_each_entry(p, &all_procs, all_node)
        if (p->sid == leader->sid && p->ctty == tty)
            p->ctty = NULL;
    spin_unlock_irqrestore(&proc_lock, flags);
    if (pgrp && pgrp != leader->pgid) {
        signal_send_pgrp(pgrp, SIGHUP, leader->pid);
        signal_send_pgrp(pgrp, SIGCONT, leader->pid);
    }
}

/* A new session leader gets the console as its controlling terminal. */
void tty_set_ctty(struct proc *p)
{
    p->ctty = &console_tty;
    console_tty.sid = p->sid;
    console_tty.pgrp = p->pgid;
}

static u32 tty_poll(struct file *f, struct poll_table *pt)
{
    struct tty *tty = ftty(f);
    poll_wait(pt, &tty->rwait);
    poll_wait(pt, &tty->owait);
    if (tty->pty)
        poll_wait(pt, &tty->pty->swrite);
    if (tty->hungup)
        return POLLIN | POLLHUP;
    bool room = !tty->pty || pty_room(tty->pty) >= 1024;
    return (readable(tty) ? POLLIN : 0) | (!tty->stopped && room ? POLLOUT : 0);
}

static void tty_close(struct file *f);

const struct chr_ops tty_ops = { .read = tty_read, .write = tty_write, .ioctl = tty_ioctl,
                                 .poll = tty_poll, .close = tty_close };

const char *tty_name(struct tty *tty)
{
    static const char names[NPTY][6] = { "ttyp0", "ttyp1", "ttyp2", "ttyp3", "ttyp4", "ttyp5",
        "ttyp6", "ttyp7", "ttyp8", "ttyp9", "ttypa", "ttypb", "ttypc", "ttypd", "ttype", "ttypf" };
    return !tty ? "-" : tty->pty ? names[tty->pty->n] : "console";
}

/* ---- pseudo-terminals ---- */

/*
 * A pair is in use from the open of /dev/ptmx until both sides are closed.
 * The slave can be opened only while the master is open and unlocked
 * (TIOCSPTLCK 0, unlockpt). Closing the master hangs up the slave: its
 * session's foreground group and leader get SIGHUP (the group SIGCONT too),
 * reads return end of file and writes EIO. Once every slave file is closed,
 * master reads return EIO. Lock order: pty_lock, then a tty's lock or
 * proc_lock.
 */

#define PTM_ROOM (QUEUE - 256)      /* master writes wait above this much queued input */

void pty_init(void)
{
    for (int i = 0; i < NPTY; i++) {
        struct pty *pt = &ptys[i];
        pt->n = i;
        pt->tty.pty = pt;
        spin_init(&pt->tty.lock, "pty-tty");
        waitqueue_init(&pt->tty.rwait, "tty-read");
        waitqueue_init(&pt->tty.owait, "tty-stopped");
        waitqueue_init(&pt->mread, "pty-master-read");
        waitqueue_init(&pt->mwrite, "pty-master-write");
        waitqueue_init(&pt->swrite, "pty-output");
    }
}

/* A pair being handed out: as new (under pty_lock). */
static void pty_reset(struct pty *pt)
{
    struct tty *tty = &pt->tty;
    tty_defaults(tty);
    tty->line_len = 0;
    tty->qhead = tty->qtail = 0;
    tty->delims = 0;
    tty->sid = tty->pgrp = 0;
    tty->ws = (struct winsize){ 24, 80, 0, 0 };
    tty->stopped = tty->lnext = tty->hungup = false;
    tty->column = tty->canon_column = 0;
    tty->rep_len = 0;
    tty->in = tty->out = tty->dropped = tty->sigs = tty->resizes = 0;
    pt->ohead = pt->otail = 0;
    pt->slaves = 0;
    pt->slave_opened = false;
    pt->locked = true;
}

/* Both sides closed (under pty_lock): free, and no process keeps it as its
   controlling terminal (the next user of the pair would get them). */
static void pty_release(struct pty *pt)
{
    unsigned long flags = spin_lock_irqsave(&proc_lock);
    struct proc *p;
    list_for_each_entry(p, &all_procs, all_node)
        if (p->ctty == &pt->tty)
            p->ctty = NULL;
    spin_unlock_irqrestore(&proc_lock, flags);
    pt->used = false;
}

bool pty_in_use(int n) { return n >= 0 && n < NPTY && ptys[n].used; }

static int ptm_open(struct file *f)
{
    unsigned long flags = spin_lock_irqsave(&pty_lock);
    for (int i = 0; i < NPTY; i++) {
        struct pty *pt = &ptys[i];
        if (pt->used)
            continue;
        pty_reset(pt);
        pt->used = pt->master = true;
        struct proc *p = current_proc();
        pt->uid = p ? p->uid : 0;               /* as devpts: the slave is the opener's */
        pt->gid = p ? p->gid : 0;
        pt->mode = 0620;
        spin_unlock_irqrestore(&pty_lock, flags);
        f->priv = &pt->tty;
        return 0;
    }
    spin_unlock_irqrestore(&pty_lock, flags);
    return -EAGAIN;
}

static bool ptm_readable(struct pty *pt)
{
    return pt->ohead != pt->otail || (pt->slave_opened && !pt->slaves);
}

static long ptm_read(struct file *f, void *buf, size_t n, bool user)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    if (!n)
        return 0;
    if (!ptm_readable(pt)) {
        if (f->flags & O_NONBLOCK)
            return -EAGAIN;
        current->wait_what = "pty master read";
        if (wait_event_interruptible(&pt->mread, ptm_readable(pt)))
            return -ERESTARTSYS;
    }
    u8 tmp[512];
    size_t got = 0;
    n = MIN(n, sizeof(tmp));
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    while (got < n && pt->otail != pt->ohead)
        tmp[got++] = pt->out[pt->otail++ % NPTY_BUF];
    spin_unlock_irqrestore(&tty->lock, flags);
    if (!got)
        return -EIO;                    /* the slave side was closed */
    wake_up(&pt->swrite);
    if (user ? copy_to_user((uintptr_t)buf, tmp, got) : (memcpy(buf, tmp, got), 0))
        return -EFAULT;
    return got;
}

/* What the master writes is typed on the slave. */
static long ptm_write(struct file *f, const void *buf, size_t n, bool user)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    char in[128];
    size_t done = 0;
    while (done < n) {
        if (queued(tty) > PTM_ROOM) {
            if (f->flags & O_NONBLOCK)
                return done ? (long)done : -EAGAIN;
            current->wait_what = "pty master write";
            if (wait_event_interruptible(&pt->mwrite, queued(tty) <= PTM_ROOM))
                return done ? (long)done : -ERESTARTSYS;
        }
        size_t c = MIN(n - done, sizeof(in));
        if (user ? copy_from_user(in, (uintptr_t)buf + done, c)
                 : (memcpy(in, (const u8 *)buf + done, c), 0))
            return done ? (long)done : -EFAULT;
        for (size_t i = 0; i < c; i++)
            tty_input_on(tty, in[i]);
        done += c;
    }
    return n;
}

static long ptm_ioctl(struct file *f, unsigned long req, uintptr_t arg)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    switch (req) {
    case TIOCGPTN:
        return copy_to_user(arg, &pt->n, sizeof(int));
    case TIOCSPTLCK: {
        int v;
        if (copy_from_user(&v, arg, sizeof(v)))
            return -EFAULT;
        pt->locked = v != 0;
        return 0;
    }
    case FIONREAD: {
        int k = (int)(pt->ohead - pt->otail);
        return copy_to_user(arg, &k, sizeof(k));
    }
    case TCGETS:
    case TIOCGWINSZ:
    case TIOCSWINSZ:                    /* the slave's (SIGWINCH to its foreground) */
        return tty_ioctl(f, req, arg);
    }
    return -ENOTTY;
}

static u32 ptm_poll(struct file *f, struct poll_table *ptab)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    poll_wait(ptab, &pt->mread);
    poll_wait(ptab, &pt->mwrite);
    u32 m = queued(tty) <= PTM_ROOM ? POLLOUT : 0;
    if (pt->ohead != pt->otail)
        m |= POLLIN;
    if (pt->slave_opened && !pt->slaves)
        m |= POLLIN | POLLHUP;
    return m;
}

static void ptm_close(struct file *f)
{
    struct tty *tty = ftty(f);
    struct pty *pt = tty->pty;
    unsigned long flags = spin_lock_irqsave(&tty->lock);
    int sid = tty->sid, pgrp = tty->pgrp;
    tty->hungup = true;
    tty->sid = tty->pgrp = 0;
    spin_unlock_irqrestore(&tty->lock, flags);
    wake_up(&tty->rwait);
    wake_up(&tty->owait);
    wake_up(&pt->swrite);
    if (pgrp) {
        signal_send_pgrp(pgrp, SIGHUP, 0);
        signal_send_pgrp(pgrp, SIGCONT, 0);
    }
    if (sid && sid != pgrp)
        signal_send_pgrp(sid, SIGHUP, 0);
    flags = spin_lock_irqsave(&pty_lock);
    pt->master = false;
    if (!pt->slaves)
        pty_release(pt);
    spin_unlock_irqrestore(&pty_lock, flags);
}

/* /dev/ttypN (devfs keeps N in the inode). */
/* The slave's owner and mode, for devfs (stat, chown, chmod). */
void pty_owner(int n, u16 *uid, u16 *gid, u16 *mode)
{
    unsigned long flags = spin_lock_irqsave(&pty_lock);
    *uid = ptys[n].uid, *gid = ptys[n].gid, *mode = ptys[n].mode;
    spin_unlock_irqrestore(&pty_lock, flags);
}

void pty_set_owner(int n, u16 uid, u16 gid, u16 mode)
{
    unsigned long flags = spin_lock_irqsave(&pty_lock);
    ptys[n].uid = uid, ptys[n].gid = gid, ptys[n].mode = mode;
    spin_unlock_irqrestore(&pty_lock, flags);
}

static int pts_open(struct file *f)
{
    struct pty *pt = &ptys[f->ip->u.data[0] % NPTY];
    unsigned long flags = spin_lock_irqsave(&pty_lock);
    if (!pt->used || !pt->master || pt->locked) {
        spin_unlock_irqrestore(&pty_lock, flags);
        return -EIO;
    }
    pt->slaves++;
    pt->slave_opened = true;
    spin_unlock_irqrestore(&pty_lock, flags);
    f->priv = &pt->tty;
    return 0;
}

/* /dev/tty: the caller's controlling terminal. */
int tty_open_ctty(struct file *f)
{
    struct proc *p = current_proc();
    if (p && !p->ctty)
        return -ENXIO;
    struct tty *tty = p ? p->ctty : &console_tty;
    struct pty *pt = tty->pty;
    if (pt) {
        unsigned long flags = spin_lock_irqsave(&pty_lock);
        if (!pt->used || !pt->master) {
            spin_unlock_irqrestore(&pty_lock, flags);
            return -ENXIO;
        }
        pt->slaves++;
        spin_unlock_irqrestore(&pty_lock, flags);
        f->priv = tty;
    }
    f->cops = &tty_ops;
    return 0;
}

static void tty_close(struct file *f)
{
    struct tty *tty = f->priv;
    if (!tty || !tty->pty)
        return;
    struct pty *pt = tty->pty;
    unsigned long flags = spin_lock_irqsave(&pty_lock);
    bool last = --pt->slaves == 0;
    if (last && !pt->master)
        pty_release(pt);
    spin_unlock_irqrestore(&pty_lock, flags);
    if (last)
        wake_up(&pt->mread);
}

const struct chr_ops ptmx_ops = { .open = ptm_open, .read = ptm_read, .write = ptm_write,
                                  .ioctl = ptm_ioctl, .poll = ptm_poll, .close = ptm_close };
const struct chr_ops pts_ops = { .open = pts_open, .read = tty_read, .write = tty_write,
                                 .ioctl = tty_ioctl, .poll = tty_poll, .close = tty_close };


/* ---- debugging ---- */

struct flagname {
    tcflag_t bit;
    const char *name;
};

static void flagstr(print_fn print, const char *what, tcflag_t v, const struct flagname *names, int n)
{
    char buf[200];
    size_t len = ksnprintf(buf, sizeof(buf), "  %-6s", what);
    for (int i = 0; i < n; i++)
        len += ksnprintf(buf + len, sizeof(buf) - len, " %s%s", v & names[i].bit ? "" : "-",
                         names[i].name);
    print("%s\n", buf);
}

void tty_print(print_fn print)
{
    struct tty *tty = &console_tty;
    static const struct flagname lf[] = {
        { ISIG, "isig" }, { ICANON, "icanon" }, { IEXTEN, "iexten" }, { ECHO, "echo" },
        { ECHOE, "echoe" }, { ECHOK, "echok" }, { ECHONL, "echonl" }, { NOFLSH, "noflsh" },
        { TOSTOP, "tostop" }, { ECHOCTL, "echoctl" }, { ECHOKE, "echoke" }, { FLUSHO, "flusho" },
    }, inf[] = { { ISTRIP, "istrip" }, { INLCR, "inlcr" }, { IGNCR, "igncr" }, { ICRNL, "icrnl" },
                 { IXON, "ixon" }, { IXANY, "ixany" }, { IMAXBEL, "imaxbel" }, { IUTF8, "iutf8" } },
       of[] = { { OPOST, "opost" }, { OLCUC, "olcuc" }, { ONLCR, "onlcr" }, { OCRNL, "ocrnl" },
                { ONOCR, "onocr" }, { ONLRET, "onlret" }, { TAB3, "tab3" } };
    print("console tty: session %d, foreground process group %d, %d rows, %d columns%s\n",
          tty->sid, tty->pgrp, tty->ws.ws_row, tty->ws.ws_col, tty->stopped ? ", output stopped" : "");
    flagstr(print, "lflag", tty->t.c_lflag, lf, ARRAY_SIZE(lf));
    flagstr(print, "iflag", tty->t.c_iflag, inf, ARRAY_SIZE(inf));
    flagstr(print, "oflag", tty->t.c_oflag, of, ARRAY_SIZE(of));
    print("  min %u, time %u; line being edited: \"%.*s\" (%d chars); queued %u entries, %d complete lines\n",
          tty->t.c_cc[VMIN], tty->t.c_cc[VTIME], tty->line_len, tty->line, tty->line_len,
          tty->qhead - tty->qtail, tty->delims);
    print("  in %lu, out %lu, dropped %lu, signals sent %lu, size changes %lu\n",
          (unsigned long)tty->in, (unsigned long)tty->out, (unsigned long)tty->dropped,
          (unsigned long)tty->sigs, (unsigned long)tty->resizes);
    for (int i = 0; i < NPTY; i++) {
        struct pty *pt = &ptys[i];
        if (!pt->used)
            continue;
        print("%s: session %d, foreground process group %d, %d rows, %d columns, master %s, "
              "%d slave files, %u bytes for the master%s\n", tty_name(&pt->tty), pt->tty.sid,
              pt->tty.pgrp, pt->tty.ws.ws_row, pt->tty.ws.ws_col, pt->master ? "open" : "closed",
              pt->slaves, pt->ohead - pt->otail, pt->tty.hungup ? ", hung up" : "");
    }
}
