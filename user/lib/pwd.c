/*
 * pwd.h and grp.h: /etc/passwd and /etc/group, read a line at a time (lines
 * and member lists of any length). The structures returned are static and
 * overwritten by the next call of the same kind: getpwent's by getpwent,
 * getpwnam's and getpwuid's by either of them. The lookups read the file
 * through a stream of their own, so they can be used inside a getpwent loop
 * without disturbing it (and the same for groups).
 */
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Split LINE at ':' into at most N fields (the last keeps the rest). */
static int fields(char *line, char **f, int n)
{
    int i = 0;
    line[strcspn(line, "\n")] = 0;
    f[i++] = line;
    while (i < n && (line = strchr(line, ':'))) {
        *line++ = 0;
        f[i++] = line;
    }
    return i;
}

/* ---- passwd ---- */

struct pwstate {
    FILE *f;
    char *line;
    size_t cap;
    struct passwd pw;
};

static struct pwstate pwent, pwlook;    /* getpwent's, and the lookups' */

/* The next well-formed entry from S's stream, or NULL at the end. */
static struct passwd *pw_next(struct pwstate *s)
{
    while (getline(&s->line, &s->cap, s->f) > 0) {
        char *f[7];
        if (fields(s->line, f, 7) < 7)
            continue;                   /* malformed */
        s->pw.pw_name = f[0];
        s->pw.pw_passwd = f[1];
        s->pw.pw_uid = (uid_t)atoi(f[2]);
        s->pw.pw_gid = (gid_t)atoi(f[3]);
        s->pw.pw_gecos = f[4];
        s->pw.pw_dir = f[5];
        s->pw.pw_shell = f[6];
        return &s->pw;
    }
    return 0;
}

void setpwent(void)
{
    if (pwent.f)
        rewind(pwent.f);
}

void endpwent(void)
{
    if (pwent.f)
        fclose(pwent.f);
    pwent.f = 0;
}

struct passwd *getpwent(void)
{
    if (!pwent.f && !(pwent.f = fopen("/etc/passwd", "re")))
        return 0;
    return pw_next(&pwent);
}

/* The first entry with NAME (or, if NAME is null, with UID). */
static struct passwd *pw_find(const char *name, uid_t uid)
{
    struct passwd *p;
    if (!(pwlook.f = fopen("/etc/passwd", "re")))
        return 0;
    while ((p = pw_next(&pwlook)) && (name ? strcmp(p->pw_name, name) != 0 : p->pw_uid != uid))
        ;
    fclose(pwlook.f);
    pwlook.f = 0;
    return p;
}

struct passwd *getpwnam(const char *name) { return pw_find(name, 0); }
struct passwd *getpwuid(uid_t uid) { return pw_find(0, uid); }

/* ---- group ---- */

struct grstate {
    FILE *f;
    char *line;
    size_t cap;
    char **mem;
    size_t memcap;
    struct group gr;
};

static struct grstate grent, grlook;

static struct group *gr_next(struct grstate *s)
{
    while (getline(&s->line, &s->cap, s->f) > 0) {
        char *f[4];
        int nf = fields(s->line, f, 4);
        if (nf < 3)
            continue;
        size_t n = 1;                   /* room for the members and the null */
        if (nf == 4)
            for (char *c = f[3]; *c; c++)
                n += *c == ',';
        n++;
        if (n > s->memcap) {
            char **m = realloc(s->mem, n * sizeof(char *));
            if (!m)
                return 0;               /* (errno is ENOMEM) */
            s->mem = m;
            s->memcap = n;
        }
        s->gr.gr_name = f[0];
        s->gr.gr_passwd = f[1];
        s->gr.gr_gid = (gid_t)atoi(f[2]);
        n = 0;
        char *save, *m;
        for (m = nf == 4 ? strtok_r(f[3], ",", &save) : 0; m; m = strtok_r(0, ",", &save))
            s->mem[n++] = m;
        s->mem[n] = 0;
        s->gr.gr_mem = s->mem;
        return &s->gr;
    }
    return 0;
}

void setgrent(void)
{
    if (grent.f)
        rewind(grent.f);
}

void endgrent(void)
{
    if (grent.f)
        fclose(grent.f);
    grent.f = 0;
}

struct group *getgrent(void)
{
    if (!grent.f && !(grent.f = fopen("/etc/group", "re")))
        return 0;
    return gr_next(&grent);
}

static struct group *gr_find(const char *name, gid_t gid)
{
    struct group *g;
    if (!(grlook.f = fopen("/etc/group", "re")))
        return 0;
    while ((g = gr_next(&grlook)) && (name ? strcmp(g->gr_name, name) != 0 : g->gr_gid != gid))
        ;
    fclose(grlook.f);
    grlook.f = 0;
    return g;
}

struct group *getgrnam(const char *name) { return gr_find(name, 0); }
struct group *getgrgid(gid_t gid) { return gr_find(0, gid); }
