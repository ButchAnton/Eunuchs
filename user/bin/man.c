/*
 * man, apropos, whatis: the on-line manual.
 *
 *   man [-a] [-w] [SECTION] NAME...     show a page (all of them with -a; -w: where it is)
 *   man -l FILE...                      format a page file
 *   man -k REGEX...  (apropos)          search the NAME lines of every page
 *   man -f NAME...   (whatis)           the NAME line of each page called NAME
 *
 * Pages are man(7) sources in /usr/share/man/manN/NAME.N (MANPATH can name
 * other trees, colon-separated). Sections are searched in the order
 * 1 8 2 3 4 5 7. A page that is only `.so manN/OTHER.N` stands for that page.
 *
 * The formatter knows the man(7) macros (.TH .SH .SS .PP .LP .P .TP .TQ .IP .HP
 * .RS .RE .B .I .BR .RB .IR .RI .BI .IB .SM .SB .nf .fi .EX .EE .br .sp .in
 * .ad .na .UR .UE .MT .ME .SY .YS .OP) and the common escapes (\fB \fI \fR
 * \fP \- \e \\ \& \(xx \[xx] \c, the space escapes). It fills and wraps text
 * to the terminal's width less a small right margin (MANWIDTH gives the
 * exact width), folds lines too wide to fit, shows bold in bold and italics
 * underlined when writing to a terminal, and pages through $MANPAGER,
 * $PAGER or "less -R". MAN_WARN_WIDTH=1 reports each folded line on
 * stderr (tools/manlint.py uses it).
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static const char *prog;
static const char *const section_order[] = { "1", "8", "2", "3", "4", "5", "7", "6", "9", 0 };

/* ================================================================ output cells */

enum { F_R, F_B, F_I };

static int width = 80;
static int styled;                      /* ANSI bold/underline */
static FILE *out;
static const char *src_path;            /* the page being formatted */
static int src_line;                    /* and its line, for MAN_WARN_WIDTH */
static int warn_width;                  /* report lines that had to be folded */

struct line {
    char *c;                            /* characters */
    unsigned char *f;                   /* their fonts */
    int n, cap;
};

static void line_add(struct line *l, int ch, int font)
{
    if (l->n + 1 >= l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->c = realloc(l->c, l->cap);
        l->f = realloc(l->f, l->cap);
    }
    l->c[l->n] = ch;
    l->f[l->n++] = font;
}

/* visible width of a span (UTF-8 continuation bytes take no column) */
static int span_width(const struct line *l, int from, int to)
{
    int w = 0;
    for (int i = from; i < to; i++)
        if ((l->c[i] & 0xc0) != 0x80)
            w++;
    return w;
}

static void emit_span(const char *c, const unsigned char *f, int n)
{
    int cur = F_R;
    for (int i = 0; i < n; i++) {
        int want = f[i];
        if (c[i] == ' ' && want == F_I)
            want = F_R;                 /* no underlined gaps */
        if (styled && want != cur) {
            fputs("\033[0m", out);
            if (want == F_B)
                fputs("\033[1m", out);
            else if (want == F_I)
                fputs("\033[4m", out);
            cur = want;
        }
        putc(c[i], out);
    }
    if (styled && cur != F_R)
        fputs("\033[0m", out);
}

/* ================================================================ the formatter */

static int fill = 1;                    /* filling text, or .nf */
static int base_indent = 7;             /* the body's indentation */
static int rel_indent;                  /* .RS */
static int rs_stack[16], rs_depth;
static int para_indent;                 /* .TP/.IP body offset (from the left margin) */
static int pending_tp;                  /* the next line is a .TP tag */
static int tp_width;
static int font = F_R, prev_font = F_R;
static int blank_pending;               /* a paragraph break before the next text */
static int at_top = 1;
static char th_name[64], th_sec[16], th_date[64], th_source[64], th_manual[128];

static struct line cur;                 /* the output line being filled */
static int cur_indent;                  /* where it starts */
static int cur_has_text;
static int tag_mode;                    /* collecting a .TP tag */
static int no_space_next;               /* the next word follows a tag's padding */
static struct line tag;

/* Put the line being built.  A line too wide for the page (a long example
 * in .nf text, or one word longer than the line) is folded, breaking at a
 * space where it can, with the rest indented a little more, so nothing is
 * lost past the right edge of the terminal. */
static void put_line_text(void)
{
    if (!cur_has_text && cur.n == 0)
        return;
    /* drop trailing spaces */
    int n = cur.n;
    while (n > 0 && cur.c[n - 1] == ' ')
        n--;
    int indent = cur_indent;
    if (warn_width && indent + span_width(&cur, 0, n) > width)
        fprintf(stderr, "%s:%d: %d columns, wider than %d\n", src_path, src_line,
                indent + span_width(&cur, 0, n), width);
    int from = 0;
    do {
        int avail = width - indent;
        if (avail < 10)
            avail = 10;
        int end = from, cols = 0;
        while (end < n) {
            int cont = (cur.c[end] & 0xc0) == 0x80;
            if (!cont && cols == avail)
                break;
            cols += !cont;
            end++;
        }
        int brk = end, next = end;
        if (end < n)
            for (int k = end; k > from; k--) {
                if (cur.c[k] != ' ')
                    continue;
                int b = k;
                while (b > from && cur.c[b - 1] == ' ')
                    b--;
                if (b > from) {         /* not inside the leading spaces */
                    brk = b;
                    next = k + 1;
                    break;
                }
            }
        for (int i = 0; i < indent; i++)
            putc(' ', out);
        emit_span(cur.c + from, cur.f + from, brk - from);
        putc('\n', out);
        while (next < n && cur.c[next] == ' ')
            next++;
        from = next;
        if (indent == cur_indent)
            indent += 4;                /* continuation lines hang */
    } while (from < n);
    cur.n = 0;
    cur_has_text = 0;
}

static int text_indent(void)
{
    return base_indent + rel_indent + para_indent;
}

static void flush_line(void)
{
    if (cur_has_text || cur.n)
        put_line_text();
    cur_indent = text_indent();
}

static void paragraph_space(void)
{
    if (!at_top)
        blank_pending = 1;
}

static void start_output(void)
{
    if (blank_pending) {
        putc('\n', out);
        blank_pending = 0;
    }
    at_top = 0;
}

/* Add one word (cells of the current line's kind) to the filled line. */
static void add_word(const struct line *w, int from, int to)
{
    if (from >= to)
        return;
    start_output();
    if (!cur_has_text && !cur.n)
        cur_indent = text_indent();
    int avail = width - cur_indent;
    int ww = span_width(w, from, to);
    int curw = span_width(&cur, 0, cur.n);
    int sep = cur_has_text && !no_space_next;
    if (cur_has_text && curw + sep + ww > avail) {
        put_line_text();
        cur_indent = text_indent();
        sep = 0;
    }
    no_space_next = 0;
    if (sep)
        line_add(&cur, ' ', F_R);
    for (int i = from; i < to; i++)
        line_add(&cur, w->c[i], w->f[i]);
    cur_has_text = 1;
}

/* A .TP tag is done: put it, then start the body on the same line if it fits. */
static void finish_tag(void)
{
    tag_mode = 0;
    start_output();
    flush_line();
    int tagw = span_width(&tag, 0, tag.n);
    para_indent = tp_width;
    cur_indent = base_indent + rel_indent;
    for (int i = 0; i < tag.n; i++)
        line_add(&cur, tag.c[i], tag.f[i]);
    cur_has_text = 1;
    if (tagw < tp_width) {
        /* the body continues on the tag's line, at the body's indentation */
        while (span_width(&cur, 0, cur.n) < tp_width)
            line_add(&cur, ' ', F_R);
        no_space_next = 1;
    } else {
        put_line_text();
        cur_indent = text_indent();
    }
    tag.n = 0;
}

/* ---- escapes ---- */

static const struct { const char *name; const char *s; } specials[] = {
    { "em", "--" }, { "en", "-" }, { "hy", "-" }, { "mi", "-" }, { "bu", "o" }, { "co", "(C)" },
    { "rg", "(R)" }, { "tm", "(TM)" }, { "aq", "'" }, { "dq", "\"" }, { "lq", "\"" }, { "rq", "\"" },
    { "oq", "`" }, { "cq", "'" }, { "ga", "`" }, { "ha", "^" }, { "ti", "~" }, { "rs", "\\" },
    { "sl", "/" }, { "ba", "|" }, { "or", "|" }, { "lB", "[" }, { "rB", "]" }, { "lC", "{" },
    { "rC", "}" }, { "la", "<" }, { "ra", ">" }, { "<-", "<-" }, { "->", "->" }, { "<=", "<=" },
    { ">=", ">=" }, { "!=", "!=" }, { "==", "==" }, { "mu", "x" }, { "di", "/" }, { "+-", "+-" },
    { "de", " deg" }, { "ct", "c" }, { "sc", "S" }, { "ps", "P" }, { "dg", "+" }, { "pl", "+" },
    { "eq", "=" }, { "at", "@" }, { "sh", "#" }, { "Do", "$" }, { "ul", "_" }, { "ru", "_" },
    { "fm", "'" }, { "sd", "\"" }, { "aa", "'" }, { 0, 0 } };

/* Expand the escapes of S into cells (fonts included) appended to L. */
static void expand(const char *s, struct line *l)
{
    for (const char *p = s; *p; p++) {
        if (*p != '\\') {
            line_add(l, (unsigned char)*p == '\t' ? ' ' : *p, font);
            continue;
        }
        p++;
        switch (*p) {
        case 0:
            return;
        case 'f': {
            p++;
            char fc = *p;
            if (fc == '(' && p[1] && p[2]) {
                p += 2;
                fc = *p == 'B' ? 'B' : *p == 'I' ? 'I' : 'R';
            } else if (fc == '[') {
                const char *e = strchr(p, ']');
                fc = e && e > p + 1 ? p[1] : 'R';
                if (e)
                    p = e;
            }
            int nf = fc == 'B' ? F_B : fc == 'I' ? F_I : fc == 'P' ? prev_font : F_R;
            if (fc == '3')
                nf = F_B;
            if (fc == '2')
                nf = F_I;
            prev_font = font;
            font = nf;
            break;
        }
        case '-': case '\'': case '`': case '.': case '%': case '|': case '^': case '/': case ',':
            if (*p != '%' && *p != '|' && *p != '^' && *p != '/' && *p != ',')
                line_add(l, *p, font);
            break;
        case 'e': case '\\':
            line_add(l, '\\', font);
            break;
        case '&':
            break;
        case ' ': case '~': case '0':
            line_add(l, '\001', font);  /* an unbreakable space (turned back into ' ') */
            break;
        case 't':
            line_add(l, ' ', font);
            break;
        case 'c':
            break;                      /* continue the line: nothing to do here */
        case '(': {
            if (!p[1] || !p[2])
                return;
            char nm[3] = { p[1], p[2], 0 };
            p += 2;
            const char *rep = "?";
            for (int i = 0; specials[i].name; i++)
                if (!strcmp(specials[i].name, nm))
                    rep = specials[i].s;
            for (const char *r = rep; *r; r++)
                line_add(l, *r, font);
            break;
        }
        case '[': {
            const char *e = strchr(p, ']');
            if (!e)
                return;
            char nm[16];
            snprintf(nm, sizeof(nm), "%.*s", (int)(e - p - 1), p + 1);
            const char *rep = "?";
            for (int i = 0; specials[i].name; i++)
                if (!strcmp(specials[i].name, nm))
                    rep = specials[i].s;
            for (const char *r = rep; *r; r++)
                line_add(l, *r, font);
            p = e;
            break;
        }
        case '*':
            /* strings: \*R \*(lq ... */
            if (p[1] == '(' && p[2] && p[3]) {
                char nm[3] = { p[2], p[3], 0 };
                p += 3;
                const char *rep = !strcmp(nm, "lq") || !strcmp(nm, "rq") ? "\"" : "";
                for (const char *r = rep; *r; r++)
                    line_add(l, *r, font);
            } else if (p[1]) {
                p++;
                if (*p == 'R')
                    for (const char *r = "(R)"; *r; r++)
                        line_add(l, *r, font);
            }
            break;
        case 's':
            /* size changes: \s+1 \s-1 \s0 */
            if (p[1] == '+' || p[1] == '-')
                p++;
            if (isdigit((unsigned char)p[1]))
                p++;
            break;
        case 'm': case 'n': case 'h': case 'v': case 'w': case 'o': case 'k': case 'z': case 'Z':
        case 'D': case 'l': case 'L': case 'x': case 'X':
            /* \h'..', \v'..', \w'..' etc.: skip the argument */
            if (p[1] == '\'') {
                const char *e = strchr(p + 2, '\'');
                if (e)
                    p = e;
            } else if (p[1] == '[') {
                const char *e = strchr(p + 2, ']');
                if (e)
                    p = e;
            } else if (p[1] == '(' && p[2] && p[3]) {
                p += 3;
            } else if (p[1]) {
                p++;
            }
            break;
        case '"':
            return;                     /* a comment */
        default:
            line_add(l, *p, font);
        }
    }
}

/* Text (filled or not) */
static void text_line(const char *s)
{
    struct line l = { 0 };
    expand(s, &l);
    if (tag_mode) {
        for (int i = 0; i < l.n; i++)
            line_add(&tag, l.c[i] == '\001' ? ' ' : l.c[i], l.f[i]);
        free(l.c);
        free(l.f);
        finish_tag();
        return;
    }
    if (!fill) {
        start_output();
        flush_line();
        cur_indent = text_indent();
        for (int i = 0; i < l.n; i++)
            line_add(&cur, l.c[i] == '\001' ? ' ' : l.c[i], l.f[i]);
        cur_has_text = 1;
        put_line_text();
        free(l.c);
        free(l.f);
        return;
    }
    /* a blank line in filled text is a paragraph break; leading space a line break */
    int only_space = 1;
    for (int i = 0; i < l.n; i++)
        if (l.c[i] != ' ')
            only_space = 0;
    if (only_space) {
        flush_line();
        paragraph_space();
        free(l.c);
        free(l.f);
        return;
    }
    if (l.n && l.c[0] == ' ')
        flush_line();
    int i = 0;
    while (i < l.n) {
        while (i < l.n && l.c[i] == ' ')
            i++;
        int s0 = i;
        while (i < l.n && l.c[i] != ' ')
            i++;
        if (i > s0) {
            for (int k = s0; k < i; k++)
                if (l.c[k] == '\001')
                    l.c[k] = ' ';
            add_word(&l, s0, i);
        }
    }
    free(l.c);
    free(l.f);
}

/* Split a request's arguments (quotes group words). */
static int split_args(const char *s, char args[][512], int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s)
            break;
        int q = *s == '"';
        if (q)
            s++;
        int k = 0;
        while (*s && (q ? *s != '"' : (*s != ' ' && *s != '\t'))) {
            if (q && *s == '"' && s[1] == '"') {
                s++;
            }
            if (*s == '\\' && s[1] == '"') {
                break;                  /* a comment */
            }
            if (k < 511)
                args[n][k++] = *s;
            s++;
        }
        if (q && *s == '"')
            s++;
        args[n][k] = 0;
        n++;
    }
    return n;
}

/* .B text, .BR a b ...: the arguments in alternating fonts, joined */
static void font_request(const char *fonts, char args[][512], int nargs, const char *rest_line)
{
    char buf[4096];
    size_t o = 0;
    const char *code[] = { "\\fR", "\\fB", "\\fI" };
    if (strlen(fonts) == 1) {
        /* .B and .I: all arguments in one font, with spaces */
        int fnt = fonts[0] == 'B' ? F_B : fonts[0] == 'I' ? F_I : F_R;
        o += snprintf(buf + o, sizeof(buf) - o, "%s", code[fnt]);
        for (int i = 0; i < nargs; i++)
            o += snprintf(buf + o, sizeof(buf) - o, "%s%s", i ? " " : "", args[i]);
        snprintf(buf + o, sizeof(buf) - o, "\\fR");
    } else {
        for (int i = 0; i < nargs; i++) {
            int fnt = fonts[i % 2] == 'B' ? F_B : fonts[i % 2] == 'I' ? F_I : F_R;
            o += snprintf(buf + o, sizeof(buf) - o, "%s%s", code[fnt], args[i]);
            if (o >= sizeof(buf))
                break;
        }
        snprintf(buf + (o < sizeof(buf) ? o : sizeof(buf) - 1), sizeof(buf) - (o < sizeof(buf) ? o : sizeof(buf) - 1), "\\fR");
    }
    (void)rest_line;
    font = F_R;
    text_line(buf);
}

static int pending_font_line;           /* .B with no arguments: the next line */
static char pending_fonts[4];

static void heading(const char *s, int indent)
{
    flush_line();
    if (!at_top)
        putc('\n', out);
    blank_pending = 0;
    at_top = 0;
    struct line l = { 0 };
    int save = font;
    font = F_B;
    expand(s, &l);
    font = save;
    for (int i = 0; i < indent; i++)
        putc(' ', out);
    for (int i = 0; i < l.n; i++)
        l.f[i] = F_B;
    emit_span(l.c, l.f, l.n);
    putc('\n', out);
    free(l.c);
    free(l.f);
    rel_indent = 0;
    rs_depth = 0;
    para_indent = 0;
    fill = 1;
    font = F_R;
    at_top = 1;                         /* no paragraph space right under a heading */
}

static void title_line(void)
{
    char left[96];
    snprintf(left, sizeof(left), "%s(%s)", th_name, th_sec);
    const char *mid = th_manual;
    int lw = strlen(left), mw = strlen(mid);
    int gap = width - 2 * lw - mw;
    if (gap < 2) {
        fprintf(out, "%s\n", left);
        return;
    }
    fprintf(out, "%s%*s%s%*s%s\n", left, gap / 2, "", mid, gap - gap / 2, "", left);
}

static void footer_line(void)
{
    flush_line();
    char right[96];
    snprintf(right, sizeof(right), "%s(%s)", th_name, th_sec);
    int lw = strlen(th_source), mw = strlen(th_date), rw = strlen(right);
    int gap = width - lw - mw - rw;
    putc('\n', out);
    if (gap < 2) {
        fprintf(out, "%s %s %s\n", th_source, th_date, right);
        return;
    }
    fprintf(out, "%s%*s%s%*s%s\n", th_source, gap / 2, "", th_date, gap - gap / 2, "", right);
}

static const char *manual_for(const char *sec)
{
    switch (sec[0]) {
    case '1': return "General Commands Manual";
    case '2': return "System Calls Manual";
    case '3': return "Library Functions Manual";
    case '4': return "Kernel Interfaces Manual";
    case '5': return "File Formats Manual";
    case '6': return "Games Manual";
    case '7': return "Miscellaneous Information Manual";
    case '8': return "System Manager's Manual";
    default: return "Eunuchs Manual";
    }
}

static void request(const char *line)
{
    char name[16];
    const char *p = line + 1;
    while (*p == ' ' || *p == '\t')
        p++;
    int k = 0;
    while (*p && *p != ' ' && *p != '\t' && k < 15)
        name[k++] = *p++;
    name[k] = 0;
    char args[20][512];
    int nargs = split_args(p, args, 20);
    if (!name[0] || name[0] == '\\')
        return;                         /* "." alone, or a comment */
    if (!strcmp(name, "TH")) {
        snprintf(th_name, sizeof(th_name), "%s", nargs > 0 ? args[0] : "");
        snprintf(th_sec, sizeof(th_sec), "%s", nargs > 1 ? args[1] : "");
        snprintf(th_date, sizeof(th_date), "%s", nargs > 2 ? args[2] : "");
        snprintf(th_source, sizeof(th_source), "%s", nargs > 3 && args[3][0] ? args[3] : "Eunuchs");
        snprintf(th_manual, sizeof(th_manual), "%s", nargs > 4 && args[4][0] ? args[4] : manual_for(th_sec));
        title_line();
        at_top = 0;
        blank_pending = 1;
        return;
    }
    if (!strcmp(name, "SH") || !strcmp(name, "SS")) {
        char buf[1024] = "";
        for (int i = 0; i < nargs; i++)
            snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s%s", i ? " " : "", args[i]);
        if (!nargs) {
            pending_font_line = name[1] == 'H' ? 'H' : 'S';
            strcpy(pending_fonts, "HD");
            return;
        }
        heading(buf, name[1] == 'H' ? 0 : 3);
        return;
    }
    if (!strcmp(name, "PP") || !strcmp(name, "LP") || !strcmp(name, "P")) {
        flush_line();
        para_indent = 0;
        tag_mode = 0;
        font = F_R;
        paragraph_space();
        return;
    }
    if (!strcmp(name, "TP")) {
        flush_line();
        paragraph_space();
        tp_width = nargs && atoi(args[0]) > 0 ? atoi(args[0]) : 7;
        para_indent = 0;
        tag_mode = 1;
        tag.n = 0;
        return;
    }
    if (!strcmp(name, "TQ")) {
        /* another tag for the same paragraph: the one before on a line of its own */
        if (no_space_next) {
            no_space_next = 0;
            put_line_text();
        }
        flush_line();
        para_indent = 0;
        tag_mode = 1;
        tag.n = 0;
        return;
    }
    if (!strcmp(name, "IP") || !strcmp(name, "HP")) {
        flush_line();
        paragraph_space();
        tp_width = nargs > 1 && atoi(args[1]) > 0 ? atoi(args[1]) : 7;
        para_indent = 0;
        if (name[0] == 'I' && nargs > 0 && args[0][0]) {
            tag_mode = 1;
            tag.n = 0;
            text_line(args[0]);         /* the tag; finish_tag sets the body indent */
        } else {
            para_indent = tp_width;
            cur_indent = text_indent();
        }
        return;
    }
    if (!strcmp(name, "RS")) {
        flush_line();
        if (rs_depth < 16)
            rs_stack[rs_depth++] = rel_indent;
        rel_indent += para_indent + (nargs && atoi(args[0]) > 0 ? atoi(args[0]) : 7);
        para_indent = 0;
        cur_indent = text_indent();
        return;
    }
    if (!strcmp(name, "RE")) {
        flush_line();
        rel_indent = rs_depth ? rs_stack[--rs_depth] : 0;
        para_indent = 0;
        cur_indent = text_indent();
        return;
    }
    if (!strcmp(name, "nf") || !strcmp(name, "EX")) {
        flush_line();
        fill = 0;
        if (name[0] == 'E')
            font = F_R;
        return;
    }
    if (!strcmp(name, "fi") || !strcmp(name, "EE")) {
        flush_line();
        fill = 1;
        return;
    }
    if (!strcmp(name, "br")) {
        flush_line();
        return;
    }
    if (!strcmp(name, "sp")) {
        flush_line();
        int n = nargs ? atoi(args[0]) : 1;
        if (n < 1)
            n = 1;
        start_output();
        for (int i = 0; i < n; i++)
            putc('\n', out);
        return;
    }
    if (!strcmp(name, "in")) {
        flush_line();
        if (nargs && (args[0][0] == '+' || args[0][0] == '-'))
            rel_indent += atoi(args[0]);
        else
            rel_indent = nargs ? atoi(args[0]) : 0;
        if (rel_indent < 0)
            rel_indent = 0;
        return;
    }
    if (!strcmp(name, "B") || !strcmp(name, "I") || !strcmp(name, "SB") || !strcmp(name, "SM")) {
        const char *f = name[0] == 'S' ? (name[1] == 'B' ? "B" : "R") : name;
        if (!nargs) {
            pending_font_line = 1;
            snprintf(pending_fonts, sizeof(pending_fonts), "%s", f);
            return;
        }
        font_request(f, args, nargs, p);
        return;
    }
    if (strlen(name) == 2 && strchr("BIR", name[0]) && strchr("BIR", name[1]) && name[0] != name[1]) {
        font_request(name, args, nargs, p);
        return;
    }
    if (!strcmp(name, "SY")) {
        /* .SY command: a synopsis line, the command in bold */
        flush_line();
        paragraph_space();
        char buf[600];
        snprintf(buf, sizeof(buf), "\\fB%s\\fR", nargs ? args[0] : "");
        text_line(buf);
        return;
    }
    if (!strcmp(name, "OP")) {
        char buf[1200];
        snprintf(buf, sizeof(buf), "[\\fB%s\\fR%s%s%s]", nargs ? args[0] : "", nargs > 1 ? " \\fI" : "",
                 nargs > 1 ? args[1] : "", nargs > 1 ? "\\fR" : "");
        text_line(buf);
        return;
    }
    if (!strcmp(name, "YS")) {
        flush_line();
        return;
    }
    if (!strcmp(name, "UR") || !strcmp(name, "MT")) {
        return;                         /* the link text follows; the address is dropped */
    }
    if (!strcmp(name, "UE") || !strcmp(name, "ME")) {
        if (nargs)
            text_line(args[0]);
        return;
    }
    /* .ad .na .hy .nh .ne .ft .ps .vs .ll .ta .so(handled earlier) .PD .DT .ns .rs and macros: ignored */
    if (!strcmp(name, "ft")) {
        font = nargs && args[0][0] == 'B' ? F_B : nargs && args[0][0] == 'I' ? F_I : F_R;
        return;
    }
}

static void format_text(const char *text)
{
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = malloc(n + 1);
        memcpy(line, p, n);
        line[n] = 0;
        p += n + (e ? 1 : 0);
        src_line++;
        if ((line[0] == '.' || line[0] == '\'') ) {
            if (line[1] == '\\' && line[2] == '"') {
                free(line);
                continue;               /* a comment */
            }
            request(line);
        } else if (pending_font_line) {
            if (pending_font_line == 'H' || pending_font_line == 'S') {
                heading(line, pending_font_line == 'H' ? 0 : 3);
            } else {
                char args[1][512];
                snprintf(args[0], sizeof(args[0]), "%s", line);
                font_request(pending_fonts, args, 1, line);
            }
            pending_font_line = 0;
        } else {
            text_line(line);
        }
        free(line);
    }
    flush_line();
    if (th_name[0])
        footer_line();
}

/* ================================================================ finding pages */

static char *read_file(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) < 0 || S_ISDIR(st.st_mode)) {
        close(fd);
        errno = EISDIR;
        return 0;
    }
    size_t cap = st.st_size + 1, n = 0;
    char *b = malloc(cap + 1);
    long r;
    while ((r = read(fd, b + n, cap - n)) > 0) {
        n += r;
        if (n == cap)
            b = realloc(b, (cap *= 2) + 1);
    }
    close(fd);
    b[n] = 0;
    return b;
}

static const char *manpath(void)
{
    const char *m = getenv("MANPATH");
    return m && *m ? m : "/usr/share/man";
}

/* The page's text, following ".so manN/x.N" (a few levels). */
static char *load_page(const char *path, char *resolved, size_t rsize)
{
    char cur_path[512];
    snprintf(cur_path, sizeof(cur_path), "%s", path);
    for (int depth = 0; depth < 4; depth++) {
        char *t = read_file(cur_path);
        if (!t)
            return 0;
        const char *s = t;
        while (*s == ' ' || *s == '\n')
            s++;
        if (strncmp(s, ".so ", 4)) {
            if (resolved)
                snprintf(resolved, rsize, "%s", cur_path);
            return t;
        }
        /* relative to the tree's top: the directory above manN */
        char target[256];
        sscanf(s + 4, "%255s", target);
        char top[512];
        snprintf(top, sizeof(top), "%s", cur_path);
        for (int k = 0; k < 2; k++) {
            char *slash = strrchr(top, '/');
            if (slash)
                *slash = 0;
        }
        snprintf(cur_path, sizeof(cur_path), "%s/%s", top, target);
        free(t);
    }
    return 0;
}

/* Paths of the pages called NAME (in SECTION, or in every section in order). */
static int find_pages(const char *section, const char *name, char found[][512], int max)
{
    int n = 0;
    char mp[1024];
    snprintf(mp, sizeof(mp), "%s", manpath());
    for (int si = 0; section_order[si] && n < max; si++) {
        const char *sec = section_order[si];
        if (section && strcmp(section, sec) && !(section[0] == sec[0] && !sec[1]))
            continue;
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s", mp);
        char *save, *dir;
        for (dir = strtok_r(tmp, ":", &save); dir && n < max; dir = strtok_r(0, ":", &save)) {
            char path[512];
            /* the section may have a suffix (3x): try NAME.SECTION exactly, then NAME.<digit>* */
            snprintf(path, sizeof(path), "%s/man%s/%s.%s", dir, sec, name, section ? section : sec);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(found[n++], 512, "%s", path);
                continue;
            }
            if (section && strcmp(section, sec)) {
                snprintf(path, sizeof(path), "%s/man%s/%s.%s", dir, sec, name, sec);
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    snprintf(found[n++], 512, "%s", path);
            }
        }
    }
    return n;
}

static int is_section(const char *s)
{
    if (!isdigit((unsigned char)s[0]))
        return 0;
    for (const char *p = s + 1; *p; p++)
        if (!isalnum((unsigned char)*p))
            return 0;
    return strlen(s) <= 4;
}

/* ================================================================ the pager */

static pid_t pager_pid;

static FILE *open_pager(void)
{
    if (!isatty(1))
        return stdout;
    const char *pg = getenv("MANPAGER");
    if (!pg || !*pg)
        pg = getenv("PAGER");
    if (!pg || !*pg)
        pg = "less -R";
    if (!strcmp(pg, "cat"))
        return stdout;
    int fds[2];
    if (pipe(fds) < 0)
        return stdout;
    fflush(stdout);
    pager_pid = fork();
    if (pager_pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return stdout;
    }
    if (pager_pid == 0) {
        dup2(fds[0], 0);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/sh", "sh", "-c", pg, (char *)0);
        _exit(127);
    }
    close(fds[0]);
    signal(SIGPIPE, SIG_IGN);
    return fdopen(fds[1], "w");
}

static void close_pager(FILE *f)
{
    if (f == stdout) {
        fflush(stdout);
        return;
    }
    fclose(f);
    int st;
    while (waitpid(pager_pid, &st, 0) < 0 && errno == EINTR)
        ;
}

static void terminal_width(void)
{
    const char *mw = getenv("MANWIDTH");
    if (mw && atoi(mw) >= 20) {
        width = atoi(mw);
        return;
    }
    struct winsize ws;
    if (isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20)
        width = ws.ws_col;
    else if (getenv("COLUMNS") && atoi(getenv("COLUMNS")) >= 20)
        width = atoi(getenv("COLUMNS"));
    /* Leave a right margin, as man-db does (78 columns of 80): a line that
     * reaches the last column leaves many terminals waiting to wrap, and
     * the pager's erase-to-end-of-line then takes its last character. */
    width -= (width + 39) / 40;
    if (width > 100)
        width = 100;                    /* long lines are hard to read */
}

static void reset_state(void)
{
    fill = 1;
    base_indent = 7;
    rel_indent = rs_depth = para_indent = 0;
    pending_tp = tag_mode = no_space_next = 0;
    font = prev_font = F_R;
    blank_pending = 0;
    at_top = 1;
    th_name[0] = th_sec[0] = th_date[0] = th_source[0] = th_manual[0] = 0;
    cur.n = 0;
    cur_has_text = 0;
    pending_font_line = 0;
}

static int show(const char *path, FILE *f)
{
    char real[512];
    char *t = load_page(path, real, sizeof(real));
    if (!t) {
        eprintf("%s: %s: %s\n", prog, path, strerror(errno));
        return 1;
    }
    out = f;
    reset_state();
    src_path = path;
    src_line = 0;
    format_text(t);
    free(t);
    return 0;
}

/* ================================================================ whatis, apropos */

struct entry {
    char names[256];                    /* "ls" or "gzip, gunzip, zcat" */
    char sec[8];
    char desc[256];
};

/* The NAME line of a page: "names \- description" */
static int name_line(const char *text, struct entry *e)
{
    const char *s = strstr(text, "\n.SH NAME");
    if (!s && !strncmp(text, ".SH NAME", 8))
        s = text - 1;
    if (!s)
        s = strstr(text, "\n.SH \"NAME\"");
    if (!s)
        return 0;
    s = strchr(s + 1, '\n');
    if (!s)
        return 0;
    s++;
    while (*s == '.') {                 /* skip requests (a stray .PP) */
        s = strchr(s, '\n');
        if (!s)
            return 0;
        s++;
    }
    const char *eol = strchr(s, '\n');
    size_t n = eol ? (size_t)(eol - s) : strlen(s);
    char raw[600];
    snprintf(raw, sizeof(raw), "%.*s", (int)n, s);
    /* plain text: escapes dropped */
    char plain[600];
    size_t o = 0;
    for (const char *p = raw; *p && o < sizeof(plain) - 1; p++) {
        if (*p == '\\') {
            p++;
            if (*p == 'f') { if (p[1]) p++; continue; }
            if (*p == '-') { plain[o++] = '-'; continue; }
            if (*p == '(' && p[1] && p[2]) { p += 2; continue; }
            if (*p == 'e') { plain[o++] = '\\'; continue; }
            if (!*p) break;
            continue;
        }
        plain[o++] = *p;
    }
    plain[o] = 0;
    char *dash = strstr(plain, " - ");
    if (!dash) {
        snprintf(e->names, sizeof(e->names), "%s", plain);
        e->desc[0] = 0;
        return 1;
    }
    *dash = 0;
    snprintf(e->names, sizeof(e->names), "%s", plain);
    snprintf(e->desc, sizeof(e->desc), "%s", dash + 3);
    return 1;
}

static struct entry *entries;
static int nentries;

/* (device, inode) of the page files read so far */
static struct { unsigned long dev, ino; } *seen;
static int nseen, capseen;

static int seen_before(unsigned long dev, unsigned long ino)
{
    for (int i = 0; i < nseen; i++)
        if (seen[i].dev == dev && seen[i].ino == ino)
            return 1;
    if (nseen == capseen)
        seen = realloc(seen, (capseen = capseen ? capseen * 2 : 512) * sizeof(*seen));
    seen[nseen].dev = dev;
    seen[nseen++].ino = ino;
    return 0;
}

static int cmp_entry(const void *a, const void *b)
{
    const struct entry *x = a, *y = b;
    int r = strcmp(x->names, y->names);
    return r ? r : strcmp(x->sec, y->sec);
}

static void load_entries(void)
{
    char mp[1024];
    snprintf(mp, sizeof(mp), "%s", manpath());
    char *save, *dir;
    int cap = 0;
    for (dir = strtok_r(mp, ":", &save); dir; dir = strtok_r(0, ":", &save)) {
        DIR *d = opendir(dir);
        if (!d)
            continue;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (strncmp(de->d_name, "man", 3) || !isdigit((unsigned char)de->d_name[3]))
                continue;
            char sub[512];
            snprintf(sub, sizeof(sub), "%s/%s", dir, de->d_name);
            DIR *sd = opendir(sub);
            if (!sd)
                continue;
            struct dirent *pe;
            while ((pe = readdir(sd))) {
                if (pe->d_name[0] == '.')
                    continue;
                char path[512];
                snprintf(path, sizeof(path), "%s/%s", sub, pe->d_name);
                /* an alias installed as a hard link: the page once */
                struct stat st;
                if (stat(path, &st) < 0 || seen_before(st.st_dev, st.st_ino))
                    continue;
                char *t = read_file(path);
                if (!t)
                    continue;
                const char *s = t;
                while (*s == ' ' || *s == '\n')
                    s++;
                struct entry e;
                if (strncmp(s, ".so ", 4) && name_line(t, &e)) {
                    const char *dot = strrchr(pe->d_name, '.');
                    snprintf(e.sec, sizeof(e.sec), "%s", dot ? dot + 1 : de->d_name + 3);
                    if (nentries == cap)
                        entries = realloc(entries, (cap = cap ? cap * 2 : 256) * sizeof(*entries));
                    entries[nentries++] = e;
                }
                free(t);
            }
            closedir(sd);
        }
        closedir(d);
    }
    qsort(entries, nentries, sizeof(*entries), cmp_entry);
}

static void print_entry(const struct entry *e)
{
    char left[300];
    snprintf(left, sizeof(left), "%s (%s)", e->names, e->sec);
    printf("%-20s - %s\n", left, e->desc);
}

static int has_name(const struct entry *e, const char *name)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", e->names);
    char *save, *t;
    for (t = strtok_r(buf, ", ", &save); t; t = strtok_r(0, ", ", &save))
        if (!strcmp(t, name))
            return 1;
    return 0;
}

static int whatis(int argc, char **argv, int i)
{
    if (i >= argc) {
        eprintf("usage: whatis NAME...\n");
        return 1;
    }
    load_entries();
    int rc = 0;
    for (; i < argc; i++) {
        int found = 0;
        for (int k = 0; k < nentries; k++)
            if (has_name(&entries[k], argv[i])) {
                print_entry(&entries[k]);
                found = 1;
            }
        if (!found) {
            printf("%s: nothing appropriate.\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int apropos(int argc, char **argv, int i)
{
    if (i >= argc) {
        eprintf("usage: apropos KEYWORD...\n");
        return 1;
    }
    load_entries();
    int rc = 0;
    for (; i < argc; i++) {
        regex_t re;
        if (regcomp(&re, argv[i], REG_EXTENDED | REG_ICASE | REG_NOSUB)) {
            eprintf("%s: bad regular expression '%s'\n", prog, argv[i]);
            return 1;
        }
        int found = 0;
        for (int k = 0; k < nentries; k++)
            if (!regexec(&re, entries[k].names, 0, 0, 0) || !regexec(&re, entries[k].desc, 0, 0, 0)) {
                print_entry(&entries[k]);
                found = 1;
            }
        regfree(&re);
        if (!found) {
            printf("%s: nothing appropriate.\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

/* ================================================================ main */

static void usage(void)
{
    eprintf("usage: man [-a] [-w] [SECTION] NAME...\n"
            "       man -l FILE...\n"
            "       man -k REGEX...    (apropos)\n"
            "       man -f NAME...     (whatis)\n");
    exit(1);
}

int main(int argc, char **argv)
{
    prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (!strcmp(prog, "apropos"))
        return apropos(argc, argv, 1);
    if (!strcmp(prog, "whatis"))
        return whatis(argc, argv, 1);
    int all = 0, where = 0, local = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--"))  {
            i++;
            break;
        }
        for (char *f = argv[i] + 1; *f; f++) {
            switch (*f) {
            case 'a': all = 1; break;
            case 'w': where = 1; break;
            case 'l': local = 1; break;
            case 'k': return apropos(argc, argv, i + 1);
            case 'f': return whatis(argc, argv, i + 1);
            default: usage();
            }
        }
    }
    if (i >= argc) {
        eprintf("What manual page do you want?\nFor example, try 'man man'.\n");
        return 1;
    }
    terminal_width();
    styled = isatty(1) && !getenv("MAN_PLAIN");
    warn_width = getenv("MAN_WARN_WIDTH") != 0;
    if (local) {
        FILE *f = where ? 0 : open_pager();
        int rc = 0;
        for (; i < argc; i++) {
            if (where)
                printf("%s\n", argv[i]);
            else
                rc |= show(argv[i], f);
        }
        if (f)
            close_pager(f);
        return rc;
    }
    const char *section = 0;
    if (i + 1 < argc && is_section(argv[i]))
        section = argv[i++];
    /* collect the pages first: then one pager for all of them */
    char (*pages)[512] = malloc(64 * 512);
    int npages = 0, rc = 0;
    for (; i < argc; i++) {
        char found[16][512];
        int n = find_pages(section, argv[i], found, 16);
        if (!n) {
            if (section)
                eprintf("No manual entry for %s in section %s\n", argv[i], section);
            else
                eprintf("No manual entry for %s\n", argv[i]);
            rc = 1;
            continue;
        }
        for (int k = 0; k < (all ? n : 1) && npages < 64; k++)
            snprintf(pages[npages++], 512, "%s", found[k]);
    }
    if (where) {
        for (int k = 0; k < npages; k++)
            printf("%s\n", pages[k]);
        return rc;
    }
    if (!npages)
        return rc;
    FILE *f = open_pager();
    for (int k = 0; k < npages; k++) {
        if (k)
            fputs("\n", f);
        rc |= show(pages[k], f);
    }
    close_pager(f);
    return rc;
}
