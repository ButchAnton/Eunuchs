/*
 * grep [-EFGcHhilnoqsvwx] [-e PATTERN]... [PATTERN] [FILE...]
 *
 * Patterns are POSIX regular expressions from the libc (regcomp(3)):
 * basic by default (-G), extended with -E, fixed strings with -F (turned
 * into a basic expression with the special characters escaped). Several -e
 * patterns, or the lines of one pattern, are alternatives. Lines are read
 * with getline, so they may be of any length.
 *
 * Exit status (as GNU grep): 0 if a line was selected, 1 if none was, 2 on
 * an error (a bad pattern, a file that can't be read), even if lines were
 * selected, except that -q exits 0 at the first selected line. -s: no
 * messages about files that can't be read.
 */
#include <ctype.h>
#include <errno.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static regex_t *res;
static int nres;
static int invert, number, count, quiet, silent, list, word, whole, only, names = -1;

static void usage(void)
{
    fprintf(stderr, "usage: grep [-EFGcHhilnoqsvwx] [-e PATTERN]... [PATTERN] [FILE...]\n");
    exit(2);
}

/* -F: a basic regular expression matching s literally */
static char *escape_fixed(const char *s)
{
    char *out = malloc(2 * strlen(s) + 1), *o = out;
    if (!out)
        return 0;
    for (; *s; s++) {
        if (strchr("\\.[*^$", *s))
            *o++ = '\\';
        *o++ = *s;
    }
    *o = 0;
    return out;
}

static int add_patterns(const char *text, int mode, int cflags)
{
    /* each line of a pattern is an alternative, as in POSIX grep */
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *one = malloc(len + 1);
        if (!one)
            return -1;
        memcpy(one, p, len);
        one[len] = 0;
        char *pat = mode == 'F' ? escape_fixed(one) : one;
        res = realloc(res, (nres + 1) * sizeof(*res));
        int r = pat && res ? regcomp(&res[nres], pat, cflags) : REG_ESPACE;
        if (r) {
            char e[100];
            regerror(r, &res[nres], e, sizeof(e));
            fprintf(stderr, "grep: '%s': %s\n", one, e);
            return -1;
        }
        nres++;
        if (pat != one)
            free(pat);
        free(one);
        if (!nl)
            return 0;
        p = nl + 1;
    }
}

static int is_word(int c)
{
    return isalnum(c) || c == '_';
}

/* The first acceptable match in line[from, len): with -w, one with no word
   character next to it; with -x, the whole line. 0 if there is one. */
static int find(const char *line, size_t len, size_t from, regmatch_t *m)
{
    for (size_t start = from; start <= len; start++) {
        int found = 0;
        regmatch_t best = { 0, 0 };
        for (int i = 0; i < nres; i++) {
            regmatch_t mm = { (regoff_t)start, (regoff_t)len };
            if (regexec(&res[i], line, 1, &mm, REG_STARTEND | (start ? REG_NOTBOL : 0)))
                continue;
            if (whole && (mm.rm_so != 0 || mm.rm_eo != (regoff_t)len))
                continue;
            if (word && ((mm.rm_so > 0 && is_word((unsigned char)line[mm.rm_so - 1])) ||
                         (mm.rm_eo < (regoff_t)len && is_word((unsigned char)line[mm.rm_eo])) ||
                         mm.rm_so == mm.rm_eo))
                continue;
            /* the leftmost of the alternatives, then the longest */
            if (!found || mm.rm_so < best.rm_so || (mm.rm_so == best.rm_so && mm.rm_eo > best.rm_eo))
                best = mm;
            found = 1;
        }
        if (found) {
            *m = best;
            return 0;
        }
        if (!word || whole)
            return -1;      /* (only -w can do better from a later start) */
    }
    return -1;
}

static int grep_file(FILE *f, const char *name, int *error)
{
    char *line = 0;
    size_t cap = 0;
    ssize_t n;
    long lineno = 0, matches = 0;
    while ((n = getline(&line, &cap, f)) >= 0) {
        lineno++;
        size_t len = (size_t)n;
        if (len && line[len - 1] == '\n')
            line[--len] = 0;
        regmatch_t m;
        int hit = find(line, len, 0, &m) == 0;
        if (hit == invert)
            continue;
        matches++;
        if (quiet)
            exit(0);
        if (list)
            break;
        if (count)
            continue;
        if (only && !invert) {
            size_t from = 0;
            while (from <= len && find(line, len, from, &m) == 0) {
                if (m.rm_eo > m.rm_so) {
                    if (names)
                        printf("%s:", name);
                    if (number)
                        printf("%ld:", lineno);
                    printf("%.*s\n", (int)(m.rm_eo - m.rm_so), line + m.rm_so);
                    from = (size_t)m.rm_eo;
                } else {
                    from = (size_t)m.rm_so + 1;
                }
            }
            continue;
        }
        if (names)
            printf("%s:", name);
        if (number)
            printf("%ld:", lineno);
        printf("%s\n", line);
    }
    if (ferror(f)) {
        if (!silent)
            fprintf(stderr, "grep: %s: %s\n", name, strerror(errno));
        *error = 1;
    }
    free(line);
    if (list && matches)
        printf("%s\n", name);
    else if (count && !quiet && !list) {
        if (names)
            printf("%s:", name);
        printf("%ld\n", matches);
    }
    return matches > 0;
}

int main(int argc, char **argv)
{
    int mode = 'G', icase = 0, error = 0, c;
    const char **pats = 0;
    int npats = 0;
    while ((c = getopt(argc, argv, "EFGcHhie:lnoqsvwx")) != -1) {
        switch (c) {
        case 'E': case 'F': case 'G': mode = c; break;
        case 'c': count = 1; break;
        case 'H': names = 1; break;
        case 'h': names = 0; break;
        case 'i': icase = 1; break;
        case 'e':
            pats = realloc(pats, (npats + 1) * sizeof(*pats));
            pats[npats++] = optarg;
            break;
        case 'l': list = 1; break;
        case 'n': number = 1; break;
        case 'o': only = 1; break;
        case 'q': quiet = 1; break;
        case 's': silent = 1; break;
        case 'v': invert = 1; break;
        case 'w': word = 1; break;
        case 'x': whole = 1; break;
        default: usage();
        }
    }
    if (!npats) {
        if (optind == argc)
            usage();
        pats = malloc(sizeof(*pats));
        pats[npats++] = argv[optind++];
    }
    int cflags = (mode == 'E' ? REG_EXTENDED : 0) | (icase ? REG_ICASE : 0);
    for (int i = 0; i < npats; i++)
        if (add_patterns(pats[i], mode, cflags))
            return 2;
    int nfiles = argc - optind, found = 0;
    if (names < 0)
        names = nfiles > 1;
    for (int k = 0; k < (nfiles ? nfiles : 1); k++) {
        const char *name = nfiles ? argv[optind + k] : "(standard input)";
        FILE *f = nfiles && strcmp(name, "-") ? fopen(name, "r") : stdin;
        if (!f) {
            if (!silent)
                fprintf(stderr, "grep: %s: %s\n", name, strerror(errno));
            error = 1;
            continue;
        }
        found |= grep_file(f, name, &error);
        if (f != stdin)
            fclose(f);
    }
    return error ? 2 : found ? 0 : 1;
}
