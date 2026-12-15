/*
 * eutils: one binary, many small tools, chosen by argv[0] (the disk image
 * has /bin/<tool> as hard links to it):
 *   echo mkdir rm rmdir touch ln mv cp wc stat head tail tee chmod chown env
 *   id crc32 profile true false yes kill date dmesg sleep strace su dbg uname clear
 *   reboot poweroff halt
 *   (ln makes hard links, or symbolic ones with -s)
 */
#include <dirent.h>
#include <errno.h>
#include <eunuchs.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *prog;

static int fail(const char *what)
{
    eprintf("%s: %s: %s\n", prog, what, strerror(errno));
    return 1;
}

/* mkdir -p: every missing directory on the way; an existing directory is fine. */
static int mkdir_p(const char *path)
{
    char buf[PATH_MAX];
    if (!*path) {
        errno = ENOENT;
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1;; p++) {
        if (*p != '/' && *p)
            continue;
        char c = *p;
        *p = 0;
        struct stat st;
        if (mkdir(buf, 0755) < 0 && !(errno == EEXIST && stat(buf, &st) == 0 && S_ISDIR(st.st_mode)))
            return -1;
        *p = c;
        if (!c)
            return 0;
        while (p[1] == '/')
            p++;
    }
}

/* rm -r: a directory's contents, then the directory. */
static int rm_tree(const char *path, int force)
{
    struct stat st;
    if (lstat(path, &st) < 0)           /* a link to a directory: the link goes, not the tree */
        return force && errno == ENOENT ? 0 : fail(path);
    if (!S_ISDIR(st.st_mode))
        return unlink(path) < 0 ? fail(path) : 0;
    DIR *d = opendir(path);
    if (!d)
        return fail(path);
    /* the names first, then the removals: removing while reading a
       directory can make the reader skip entries */
    char **names = 0;
    int n = 0, cap = 0, rc = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            names = realloc(names, cap * sizeof(char *));
        }
        names[n++] = strdup(de->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        char sub[PATH_MAX];
        snprintf(sub, sizeof(sub), "%s/%s", path, names[i]);
        rc |= rm_tree(sub, force);
        free(names[i]);
    }
    free(names);
    if (rmdir(path) < 0)
        rc = fail(path);
    return rc;
}

/* Copy a file; a new one gets from's permission bits (less the umask). */
static int copy(const char *from, const char *to)
{
    int in = open(from, O_RDONLY);
    if (in < 0)
        return fail(from);
    struct stat st, dst;
    mode_t mode = fstat(in, &st) == 0 ? st.st_mode & 0777 : 0644;
    if (stat(to, &dst) == 0 && dst.st_dev == st.st_dev && dst.st_ino == st.st_ino) {
        close(in);
        eprintf("cp: %s and %s are the same file\n", from, to);
        return 1;               /* O_TRUNC would empty it */
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
        close(in);
        return fail(to);
    }
    char buf[4096];
    long n;
    int rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n) {
            rc = fail(to);
            break;
        }
    close(in);
    close(out);
    return rc;
}

/* cp -r: a directory and everything in it (names read first, as rm_tree) */
static int copy_tree(const char *from, const char *to, int top)
{
    struct stat st;
    /* inside a tree, a symbolic link is copied as a link (GNU cp -r) */
    if ((top ? stat(from, &st) : lstat(from, &st)) < 0)
        return fail(from);
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        long n = readlink(from, target, sizeof(target) - 1);
        if (n < 0)
            return fail(from);
        target[n] = 0;
        unlink(to);
        return symlink(target, to) < 0 ? fail(to) : 0;
    }
    if (!S_ISDIR(st.st_mode))
        return copy(from, to);
    /* the names first (before `to` may appear among them), then the copies */
    DIR *d = opendir(from);
    if (!d)
        return fail(from);
    char **names = 0;
    int n = 0, cap = 0, rc = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **more = realloc(names, cap * sizeof(char *));
            if (!more) {
                closedir(d);
                errno = ENOMEM;
                rc = fail(from);
                goto out;
            }
            names = more;
        }
        if (!(names[n] = strdup(de->d_name))) {
            closedir(d);
            errno = ENOMEM;
            rc = fail(from);
            goto out;
        }
        n++;
    }
    closedir(d);
    if (mkdir(to, st.st_mode & 0777) < 0 && errno != EEXIST) {
        rc = fail(to);
        goto out;
    }
    struct stat tst;
    if (stat(to, &tst) == 0 && tst.st_dev == st.st_dev && tst.st_ino == st.st_ino) {
        eprintf("cp: %s and %s are the same directory\n", from, to);
        rc = 1;
        goto out;
    }
    for (int i = 0; i < n; i++) {
        char a[PATH_MAX], b[PATH_MAX];
        snprintf(a, sizeof(a), "%s/%s", from, names[i]);
        snprintf(b, sizeof(b), "%s/%s", to, names[i]);
        /* a copy made inside the tree being copied: not copied again */
        struct stat as, ts;
        if (stat(a, &as) == 0 && stat(to, &ts) == 0 && as.st_dev == ts.st_dev && as.st_ino == ts.st_ino)
            continue;
        rc |= copy_tree(a, b, 0);
    }
out:
    for (int i = 0; i < n; i++)
        free(names[i]);
    free(names);
    return rc;
}

/* ln [-s] [-f] [-n] TARGET LINK, or ln [-s] [-f] TARGET... DIR */
static int ln_main(int argc, char **argv)
{
    int i = 1, sym = 0, force = 0, no_deref = 0, rc = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (char *f = argv[i] + 1; *f; f++) {
            if (*f == 's') sym = 1;
            else if (*f == 'f') force = 1;
            else if (*f == 'n') no_deref = 1;
            else {
                eprintf("ln: unknown option -%c\nusage: ln [-sfn] TARGET LINK | ln [-sfn] TARGET... DIR\n", *f);
                return 2;
            }
        }
    }
    if (argc - i < 1) {
        eprintf("usage: ln [-sfn] TARGET LINK | ln [-sfn] TARGET... DIR\n");
        return 2;
    }
    const char *dest = argc - i == 1 ? "." : argv[argc - 1];
    int nsrc = argc - i == 1 ? 1 : argc - i - 1;
    struct stat st;
    /* into a directory: DEST/name (a link to a directory counts, unless -n) */
    int into = (no_deref ? lstat(dest, &st) : stat(dest, &st)) == 0 && S_ISDIR(st.st_mode);
    if (nsrc > 1 && !into) {
        eprintf("ln: %s: not a directory\n", dest);
        return 1;
    }
    for (int k = 0; k < nsrc; k++) {
        const char *src = argv[i + k];
        char link_path[PATH_MAX];
        if (into) {
            const char *base = strrchr(src, '/') ? strrchr(src, '/') + 1 : src;
            snprintf(link_path, sizeof(link_path), "%s/%s", dest, base);
        } else {
            snprintf(link_path, sizeof(link_path), "%s", dest);
        }
        if (force)
            unlink(link_path);
        if ((sym ? symlink(src, link_path) : link(src, link_path)) < 0)
            rc = fail(link_path);
    }
    return rc;
}

/* cp [-r] SOURCE... DEST: into DEST/name when DEST is a directory (or there
   are several sources); directories only with -r */
static int cp_main(int argc, char **argv)
{
    int i = 1, recursive = 0, rc = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (char *f = argv[i] + 1; *f; f++) {
            if (*f == 'r' || *f == 'R') {
                recursive = 1;
            } else {
                eprintf("cp: unknown option -%c\nusage: cp [-r] SOURCE... DEST\n", *f);
                return 2;
            }
        }
    }
    if (argc - i < 2) {
        eprintf("usage: cp [-r] SOURCE... DEST\n");
        return 2;
    }
    const char *dest = argv[argc - 1];
    struct stat st;
    int into = stat(dest, &st) == 0 && S_ISDIR(st.st_mode);
    if (argc - i > 2 && !into) {
        eprintf("cp: %s: not a directory\n", dest);
        return 1;
    }
    for (; i < argc - 1; i++) {
        const char *src = argv[i];
        char target[PATH_MAX];
        if (into) {
            /* the last name in src, ignoring trailing slashes (src/ -> src) */
            size_t len = strlen(src);
            while (len > 1 && src[len - 1] == '/')
                len--;
            const char *base = src + len;
            while (base > src && base[-1] != '/')
                base--;
            snprintf(target, sizeof(target), "%s/%.*s", dest, (int)(src + len - base), base);
        } else {
            snprintf(target, sizeof(target), "%s", dest);
        }
        struct stat ss;
        if (stat(src, &ss) == 0 && S_ISDIR(ss.st_mode) && !recursive) {
            eprintf("cp: %s is a directory (use -r)\n", src);
            rc = 1;
            continue;
        }
        rc |= copy_tree(src, target, 1);
    }
    return rc;
}

static int open_in(const char *path)
{
    if (!path || !strcmp(path, "-"))
        return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        fail(path);
    return fd;
}

/* head and tail: -n COUNT (tail: +COUNT, from line COUNT on) or -COUNT */
static int line_count(int argc, char **argv, int *i, long *n, int *from)
{
    const char *arg = 0;
    *i = 1;
    *n = 10;
    *from = 0;
    if (argc > 1 && !strncmp(argv[1], "-n", 2)) {
        if (argv[1][2])
            arg = argv[1] + 2;
        else if (argc > 2)
            arg = argv[2], *i = 2;
        else
            arg = "";
        *i += 1;
    } else if (argc > 1 && argv[1][0] == '-' && argv[1][1] >= '0' && argv[1][1] <= '9') {
        arg = argv[1] + 1;              /* -NUM, the traditional form */
        *i = 2;
    }
    if (!arg)
        return 0;
    if (*arg == '+' && !strcmp(prog, "tail"))
        *from = 1, arg++;
    char *end;
    *n = strtol(arg, &end, 10);
    if (!*arg || *end || *n < 0) {
        eprintf("%s: invalid number of lines: '%s'\n", prog, arg);
        return -1;
    }
    return 0;
}

static int head(int argc, char **argv)
{
    long n;
    int i, from;
    if (line_count(argc, argv, &i, &n, &from) < 0)
        return 1;
    int fd = open_in(i < argc ? argv[i] : 0);
    if (fd < 0)
        return 1;
    char c;
    while (n > 0 && read(fd, &c, 1) == 1) {
        putchar(c);
        if (c == '\n')
            n--;
    }
    return 0;
}

static int tail(int argc, char **argv)
{
    long n;
    int i, from;
    if (line_count(argc, argv, &i, &n, &from) < 0)
        return 1;
    int fd = open_in(i < argc ? argv[i] : 0);
    if (fd < 0)
        return 1;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    long r;
    while ((r = read(fd, buf + len, cap - len)) > 0) {
        len += r;
        if (len == cap)
            buf = realloc(buf, cap *= 2);
    }
    size_t start = len;
    if (from) {
        /* +N: from line N on (+0 and +1: everything) */
        start = 0;
        for (long line = 1; line < n && start < len; start++)
            line += buf[start] == '\n';
    } else if (n > 0) {
        long lines = 0;
        while (start > 0) {
            if (buf[start - 1] == '\n' && start != len && ++lines == n)
                break;
            start--;
        }
    }
    write(1, buf + start, len - start);
    return 0;
}

static int tee(int argc, char **argv)
{
    int fd = argc > 1 ? open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    if (argc > 1 && fd < 0)
        return fail(argv[1]);
    char buf[512];
    long n;
    while ((n = read(0, buf, sizeof(buf))) > 0) {
        write(1, buf, n);
        if (fd >= 0)
            write(fd, buf, n);
    }
    return 0;
}

static int lookup_user(const char *name, int *uid, int *gid, char *home, size_t hlen,
                       char *shell, size_t slen)
{
    char buf[1024];
    int fd = open("/etc/passwd", O_RDONLY);
    long n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0)
        close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    for (char *line = buf; line && *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *f[7];
        int k = 0;
        for (char *p = line; k < 7; k++) {
            f[k] = p;
            p = strchr(p, ':');
            if (!p)
                break;
            *p++ = 0;
        }
        if (k >= 5 && (!strcmp(f[0], name) || (*name >= '0' && *name <= '9' && atoi(name) == atoi(f[2])))) {
            *uid = atoi(f[2]);
            *gid = atoi(f[3]);
            snprintf(home, hlen, "%s", k >= 5 ? f[5] : "/");
            if (shell)
                snprintf(shell, slen, "%s", k >= 6 && f[6][0] ? f[6] : "/bin/sh");
            return 0;
        }
        line = next;
    }
    return -1;
}

/* A signal by name (HUP, SIGHUP, any case) or number; -1 if there is none. */
static const struct { const char *name; int num; } signals[] = {
#define X(name, num, act, desc) { #name, num },
    SIGNALS(X)
#undef X
};
#define NSIGNALS ((int)(sizeof(signals) / sizeof(signals[0])))

static int signum(const char *s)
{
    if (*s >= '0' && *s <= '9') {
        char *end;
        long n = strtol(s, &end, 10);
        return *end || n >= NSIG ? -1 : (int)n;
    }
    for (int i = 0; i < NSIGNALS; i++)
        if (!strcasecmp(s, signals[i].name) || !strcasecmp(s, signals[i].name + 3))
            return signals[i].num;
    return -1;
}

static const char *signame(int sig)
{
    for (int i = 0; i < NSIGNALS; i++)
        if (signals[i].num == sig)
            return signals[i].name + 3;
    return NULL;
}

/* kill [-s SIG | -SIG] PID... | kill -l [SIG...] */
static int kill_main(int argc, char **argv)
{
    int sig = SIGTERM, i = 1, rc = 0;
    if (argc > 1 && !strcmp(argv[1], "-l")) {
        if (argc == 2) {
            for (int k = 0; k < NSIGNALS; k++)
                printf("%2d %-6s %s\n", signals[k].num, signals[k].name + 3, strsignal(signals[k].num));
            return 0;
        }
        /* a number (or an exit status 128+N) to its name, a name to its number */
        for (i = 2; i < argc; i++) {
            int n = signum(argv[i]);
            if (argv[i][0] >= '0' && argv[i][0] <= '9') {
                n = atoi(argv[i]);
                n = n > 128 ? n - 128 : n;
                if (signame(n))
                    printf("%s\n", signame(n));
                else
                    n = -1;
            } else if (n >= 0) {
                printf("%d\n", n);
            }
            if (n < 0) {
                eprintf("kill: unknown signal %s\n", argv[i]);
                rc = 1;
            }
        }
        return rc;
    }
    if (argc > 2 && !strcmp(argv[1], "-s")) {
        sig = signum(argv[2]);
        i = 3;
    } else if (argc > 1 && argv[1][0] == '-' && strcmp(argv[1], "--")) {
        sig = signum(argv[1] + 1);
        i = 2;
    }
    if (sig < 0) {
        eprintf("kill: unknown signal %s (kill -l lists them)\n", argv[i - 1]);
        return 2;
    }
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i == argc) {
        eprintf("usage: kill [-s SIG | -SIG] PID...   (negative PID: a process group)\n"
                "       kill -l [SIG...]\n");
        return 2;
    }
    for (; i < argc; i++) {
        char *end;
        long pid = strtol(argv[i], &end, 10);
        if (*end || end == argv[i]) {
            eprintf("kill: %s: not a process id (job specs like %%1 need the shell's kill)\n",
                    argv[i]);
            rc = 1;
        } else if (kill((int)pid, sig) < 0) {
            rc = fail(argv[i]);
        }
    }
    return rc;
}

/*
 * chmod and chown -R: fn on path, then, for a directory, on everything in it
 * (names read first, as rm_tree). Inside the tree symbolic links are left
 * alone: neither followed nor changed (the kernel has no lchown).
 */
static int walk(const char *path, int top, int recursive, int (*fn)(const char *, struct stat *))
{
    struct stat st;
    if ((top ? stat(path, &st) : lstat(path, &st)) < 0)
        return fail(path);
    if (S_ISLNK(st.st_mode))
        return 0;
    if (!recursive || !S_ISDIR(st.st_mode))
        return fn(path, &st);
    char **names = 0;
    int n = 0, cap = 0, rc = 0;
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (n == cap) {
                char **more = realloc(names, (cap = cap ? cap * 2 : 32) * sizeof(char *));
                if (!more)
                    break;
                names = more;
            }
            if (!(names[n] = strdup(de->d_name)))
                break;
            n++;
        }
        closedir(d);
    }
    rc |= fn(path, &st);
    if (!d)
        rc = fail(path);
    for (int i = 0; i < n; i++) {
        char sub[PATH_MAX];
        snprintf(sub, sizeof(sub), "%s/%s", path, names[i]);
        rc |= walk(sub, 0, 1, fn);
        free(names[i]);
    }
    free(names);
    return rc;
}

/*
 * A chmod mode applied to a file's mode `old`: octal (at most 07777), or
 * symbolic clauses separated by commas, each [ugoa]*, then one or more
 * actions: an operator - + = and either permission letters [rwxXst]* or
 * one of u g o (copy that class's bits). With no u g o a, the bits set in
 * the umask are left alone (POSIX). Returns the new mode, or -1 if the mode
 * is not valid.
 */
static mode_t cmask;

static long apply_mode(const char *spec, mode_t old, int isdir)
{
    if (*spec >= '0' && *spec <= '7') {
        char *end;
        long m = strtol(spec, &end, 8);
        return *end || m > 07777 ? -1 : m;
    }
    mode_t mode = old & 07777;
    const char *p = spec;
    for (;;) {
        mode_t who = 0;
        for (; strchr("ugoa", *p) && *p; p++)
            who |= *p == 'u' ? 04700 : *p == 'g' ? 02070 : *p == 'o' ? 01007 : 07777;
        if (!*p || !strchr("+-=", *p))
            return -1;
        while (*p && strchr("+-=", *p)) {
            char op = *p++;
            mode_t bits = 0;
            if (*p && strchr("ugo", *p)) {
                int shift = *p == 'u' ? 6 : *p == 'g' ? 3 : 0;
                bits = ((mode >> shift) & 7) * 0111;
                p++;
            } else {
                for (; *p && strchr("rwxXst", *p); p++)
                    bits |= *p == 'r' ? 0444 : *p == 'w' ? 0222 : *p == 'x' ? 0111
                          : *p == 'X' ? (isdir || (mode & 0111) ? 0111 : 0)
                          : *p == 's' ? 06000 : 01000;
            }
            mode_t mask = who ? who : 07777 & ~cmask;
            if (op == '=')
                mode &= ~(who ? who : 07777);
            if (op == '-')
                mode &= ~(bits & mask);
            else
                mode |= bits & mask;
        }
        if (!*p)
            return mode;
        if (*p++ != ',')
            return -1;
    }
}

static const char *mode_spec;

static int chmod_one(const char *path, struct stat *st)
{
    long mode = apply_mode(mode_spec, st->st_mode, S_ISDIR(st->st_mode));
    return chmod(path, (int)mode) < 0 ? fail(path) : 0;
}

/* chmod [-R] MODE FILE... */
static int chmod_main(int argc, char **argv)
{
    int i = 1, recursive = 0, rc = 0;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (argv[i][0] != '-' || strspn(argv[i] + 1, "R") != strlen(argv[i] + 1) || !argv[i][1])
            break;                      /* -w and the like are modes */
        recursive = 1;
    }
    if (argc - i < 2) {
        eprintf("usage: chmod [-R] MODE FILE...   (MODE: octal, or like u+x,go-w)\n");
        return 2;
    }
    mode_spec = argv[i++];
    cmask = umask(0);
    umask(cmask);
    if (apply_mode(mode_spec, 0, 0) < 0 || apply_mode(mode_spec, 0, 1) < 0) {
        eprintf("chmod: invalid mode: '%s'\n", mode_spec);
        return 1;
    }
    for (; i < argc; i++)
        rc |= walk(argv[i], 1, recursive, chmod_one);
    return rc;
}

/* A user or group: a name in /etc/passwd or /etc/group, or a number. */
static int name_or_number(const char *s, int group, int *id, int *login_gid)
{
    struct passwd *pw = group ? NULL : getpwnam(s);
    struct group *gr = group ? getgrnam(s) : NULL;
    if (pw) {
        *id = (int)pw->pw_uid;
        if (login_gid)
            *login_gid = (int)pw->pw_gid;
        return 0;
    }
    if (gr) {
        *id = (int)gr->gr_gid;
        return 0;
    }
    char *end;
    long n = strtol(s, &end, 10);
    if (!*s || *end || n < 0 || n > 0x7fffffff)
        return -1;
    *id = (int)n;
    if (login_gid) {
        pw = getpwuid((uid_t)n);
        *login_gid = pw ? (int)pw->pw_gid : -1;
    }
    return 0;
}

static int own_uid, own_gid;

static int chown_one(const char *path, struct stat *st)
{
    (void)st;
    return chown(path, own_uid, own_gid) < 0 ? fail(path) : 0;
}

/* chown [-R] USER[:[GROUP]] | :GROUP FILE... */
static int chown_main(int argc, char **argv)
{
    int i = 1, recursive = 0, rc = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-R")) {
            eprintf("chown: unknown option %s\n", argv[i]);
            argc = 0;                   /* the usage message */
            break;
        }
        recursive = 1;
    }
    if (argc - i < 2) {
        eprintf("usage: chown [-R] USER[:[GROUP]] FILE...   or   chown [-R] :GROUP FILE...\n");
        return 2;
    }
    char spec[128];
    snprintf(spec, sizeof(spec), "%s", argv[i++]);
    char *colon = strchr(spec, ':');
    if (colon)
        *colon = 0;
    int login_gid = -1;
    own_uid = own_gid = -1;
    if (*spec && name_or_number(spec, 0, &own_uid, &login_gid) < 0) {
        eprintf("chown: invalid user: '%s'\n", spec);
        return 1;
    }
    if (colon && colon[1] && name_or_number(colon + 1, 1, &own_gid, NULL) < 0) {
        eprintf("chown: invalid group: '%s'\n", colon + 1);
        return 1;
    }
    if (colon && !colon[1] && *spec) {
        if (login_gid < 0) {
            eprintf("chown: %s has no login group\n", spec);
            return 1;
        }
        own_gid = login_gid;            /* USER: the user's login group */
    }
    for (; i < argc; i++)
        rc |= walk(argv[i], 1, recursive, chown_one);
    return rc;
}

/* mv [-f] SOURCE DEST, or mv [-f] SOURCE... DIR; across file systems a copy
   and a removal */
static int mv_main(int argc, char **argv)
{
    int i = 1, rc = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-f")) {
            eprintf("mv: unknown option %s\n", argv[i]);
            argc = 0;
            break;
        }
    }
    if (argc - i < 2) {
        eprintf("usage: mv [-f] SOURCE DEST | mv [-f] SOURCE... DIR\n");
        return 2;
    }
    const char *dest = argv[argc - 1];
    struct stat st;
    int into = stat(dest, &st) == 0 && S_ISDIR(st.st_mode);
    if (argc - i > 2 && !into) {
        eprintf("mv: %s: not a directory\n", dest);
        return 1;
    }
    for (; i < argc - 1; i++) {
        const char *src = argv[i];
        char target[PATH_MAX];
        if (into) {
            size_t len = strlen(src);
            while (len > 1 && src[len - 1] == '/')
                len--;
            const char *base = src + len;
            while (base > src && base[-1] != '/')
                base--;
            snprintf(target, sizeof(target), "%s/%.*s", dest, (int)(src + len - base), base);
        } else {
            snprintf(target, sizeof(target), "%s", dest);
        }
        if (rename(src, target) == 0)
            continue;
        if (errno != EXDEV) {
            rc = fail(src);
            continue;
        }
        if (copy_tree(src, target, 0) == 0)
            rc |= rm_tree(src, 0);
        else
            rc = 1;
    }
    return rc;
}

/* wc [-clmw] [FILE...]: lines, words, characters (UTF-8), bytes */
static int wc_flags;        /* 1 lines, 2 words, 4 characters, 8 bytes */
static long wc_total[4];

static void wc_print(const long *c, const char *name)
{
    int first = 1;
    for (int k = 0; k < 4; k++)
        if (wc_flags & (1 << k)) {
            printf(first ? "%7ld" : " %7ld", c[k]);
            first = 0;
        }
    if (name)
        printf(" %s", name);
    printf("\n");
}

static int wc(int fd, const char *name)
{
    char buf[4096];
    long n, c[4] = { 0, 0, 0, 0 };
    int inword = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        c[3] += n;
        for (long i = 0; i < n; i++) {
            unsigned char b = (unsigned char)buf[i];
            c[0] += b == '\n';
            c[2] += (b & 0xc0) != 0x80;     /* not a UTF-8 continuation byte */
            int sp = b == ' ' || (b >= '\t' && b <= '\r');
            c[1] += !sp && !inword;
            inword = !sp;
        }
    }
    if (n < 0)
        return fail(name ? name : "standard input");
    for (int k = 0; k < 4; k++)
        wc_total[k] += c[k];
    wc_print(c, name);
    return 0;
}

static int wc_main(int argc, char **argv)
{
    int i = 1, rc = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        static const char wc_opts[] = "lwmc";   /* (one array: tcc doesn't merge literals) */
        for (char *f = argv[i] + 1; *f; f++) {
            const char *o = *f ? strchr(wc_opts, *f) : NULL;
            if (!o) {
                eprintf("wc: unknown option -%c\nusage: wc [-clmw] [FILE...]\n", *f);
                return 2;
            }
            wc_flags |= 1 << (o - wc_opts);
        }
    }
    if (!wc_flags)
        wc_flags = 1 | 2 | 8;
    if (i == argc)
        return wc(0, 0);
    int nfiles = argc - i;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-")) {
            rc |= wc(0, "-");
            continue;
        }
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0) {
            rc = fail(argv[i]);
            continue;
        }
        rc |= wc(fd, argv[i]);
        close(fd);
    }
    if (nfiles > 1)
        wc_print(wc_total, "total");
    return rc;
}

/* id [-u | -g | -G] [-n] [-r] [USER]: from /etc/passwd and /etc/group. The
   kernel has no supplementary groups: a user's groups are the ones in
   /etc/group that name them, after their (effective, or login) group. */

/* An id as a name (-n: a number if it has none), as key=N(name), as N(name)
   (key ""), or as N alone (key NULL). */
static void print_id(const char *key, int id, int group, int name_only)
{
    struct passwd *pw = group ? NULL : getpwuid((uid_t)id);
    struct group *gr = group ? getgrgid((gid_t)id) : NULL;
    const char *name = pw ? pw->pw_name : gr ? gr->gr_name : NULL;
    if (name_only)
        printf("%s", name ? name : "");
    if (name_only && !name)
        printf("%d", id);
    if (name_only)
        return;
    if (key && *key)
        printf("%s=", key);
    printf("%d", id);
    if (key && name)
        printf("(%s)", name);
}

static int id_main(int argc, char **argv)
{
    int i = 1, only = 0, names = 0, real = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (char *f = argv[i] + 1; *f; f++) {
            if (*f == 'u' || *f == 'g' || *f == 'G')
                only = *f;
            else if (*f == 'n')
                names = 1;
            else if (*f == 'r')
                real = 1;
            else {
                eprintf("id: unknown option -%c\nusage: id [-u | -g | -G] [-n] [-r] [USER]\n", *f);
                return 2;
            }
        }
    }
    if (argc - i > 1 || ((names || real) && !only)) {
        eprintf("usage: id [-u | -g | -G] [-n] [-r] [USER]\n");
        return 2;
    }
    int uid = getuid(), gid = getgid(), euid = geteuid(), egid = getegid();
    char user[64] = "";
    struct passwd *pw;
    if (i < argc) {
        int u;
        if (name_or_number(argv[i], 0, &u, NULL) < 0 || !(pw = getpwuid((uid_t)u))) {
            eprintf("id: '%s': no such user\n", argv[i]);
            return 1;
        }
        uid = euid = (int)pw->pw_uid;
        gid = egid = (int)pw->pw_gid;
    }
    if ((pw = getpwuid((uid_t)euid)) != NULL)
        snprintf(user, sizeof(user), "%s", pw->pw_name);
    /* the groups: the effective group, then the others naming the user */
    int groups[32], ngroups = 0;
    groups[ngroups++] = egid;
    struct group *g;
    setgrent();
    while (*user && (g = getgrent()) && ngroups < 32) {
        int dup = 0;
        for (int k = 0; k < ngroups; k++)
            dup |= groups[k] == (int)g->gr_gid;
        for (char **m = g->gr_mem; !dup && *m; m++)
            if (!strcmp(*m, user)) {
                groups[ngroups++] = (int)g->gr_gid;
                break;
            }
    }
    endgrent();
    if (only == 'u' || only == 'g') {
        print_id(0, only == 'u' ? (real ? uid : euid) : (real ? gid : egid), only == 'g', names);
    } else if (only == 'G') {
        for (int k = 0; k < ngroups; k++) {
            if (k)
                putchar(' ');
            print_id(0, groups[k], 1, names);
        }
    } else {
        print_id("uid", uid, 0, 0);
        putchar(' ');
        print_id("gid", gid, 1, 0);
        if (euid != uid) {
            putchar(' ');
            print_id("euid", euid, 0, 0);
        }
        if (egid != gid) {
            putchar(' ');
            print_id("egid", egid, 1, 0);
        }
        printf(" groups=");
        for (int k = 0; k < ngroups; k++) {
            if (k)
                putchar(',');
            print_id("", groups[k], 1, 0);
        }
    }
    putchar('\n');
    return 0;
}

/* env [-i] [-u NAME]... [NAME=VALUE]... [COMMAND [ARG...]] */
static int env_main(int argc, char **argv)
{
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "-i") || !strcmp(argv[i], "-")) {
            static char *none[1];
            environ = none;             /* setenv copies it before adding */
        } else if (!strcmp(argv[i], "-u") && i + 1 < argc) {
            unsetenv(argv[++i]);
        } else if (!strncmp(argv[i], "-u", 2) && argv[i][2]) {
            unsetenv(argv[i] + 2);
        } else {
            eprintf("env: unknown option %s\nusage: env [-i] [-u NAME]... [NAME=VALUE]... [COMMAND [ARG...]]\n",
                    argv[i]);
            return 125;
        }
    }
    for (; i < argc && strchr(argv[i], '='); i++) {
        char *eq = strchr(argv[i], '=');
        *eq = 0;
        if (setenv(argv[i], eq + 1, 1) < 0) {
            fail(argv[i]);
            return 125;
        }
    }
    if (i == argc) {
        for (char **e = environ; *e; e++)
            printf("%s\n", *e);
        return 0;
    }
    execvp(argv[i], argv + i);
    int notfound = errno == ENOENT;
    fail(argv[i]);
    return notfound ? 127 : 126;
}

/* yes [STRING...]: the strings (or y), a line at a time, until output fails */
static int yes_main(int argc, char **argv)
{
    size_t len = 2;
    for (int i = 1; i < argc; i++)
        len += strlen(argv[i]) + 1;
    size_t cap = len < 4096 ? 4096 : len, n = 0;
    char *buf = malloc(cap);
    if (!buf)
        return fail("yes");
    if (argc < 2) {
        buf[n++] = 'y';
        buf[n++] = '\n';
    }
    for (int i = 1; i < argc; i++) {
        size_t k = strlen(argv[i]);
        memcpy(buf + n, argv[i], k);
        n += k;
        buf[n++] = i + 1 < argc ? ' ' : '\n';
    }
    /* whole lines, as many as fit, to a write */
    for (len = n; n + len <= cap; n += len)
        memcpy(buf + n, buf, len);
    for (;;) {
        for (size_t off = 0; off < n;) {
            long w = write(1, buf + off, n - off);
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0)
                return fail("standard output");
            off += (size_t)w;
        }
    }
}

/*
 * profile start [hz] | stop | report | clear | dump [host-path] | run CMD [ARGS...]
 * The kernel's sampling profiler (kernel and user stacks, all CPUs).
 * `run` profiles one command from start to finish, prints the report and
 * exits with the command's status (127/126 if it could not be run);
 * `dump` writes the samples to the Mac (default build/profile.bin) for
 * `make flamegraph`.
 */
static int profile_cmd(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "report";
    int status = 0;
    if (!strcmp(sub, "start"))
        return dbg_profile(1, argc > 2 ? atoi(argv[2]) : 0) ? fail("profile") : 0;
    if (!strcmp(sub, "stop"))
        return dbg_profile(0, 0);
    if (!strcmp(sub, "clear"))
        return dbg_profile(2, 0);
    if (!strcmp(sub, "dump")) {
        const char *path = argc > 2 ? argv[2] : "build/profile.bin";
        if (dbg_profile(3, (long)path))
            return fail("profile dump (semihosting not enabled?)");
        printf("samples written to %s on the host; run `make flamegraph` there\n", path);
        return 0;
    }
    if (!strcmp(sub, "run") && argc > 2) {
        /* a close-on-exec pipe: the child writes errno to it if exec fails */
        int fds[2], err = 0;
        if (pipe2(fds, O_CLOEXEC) < 0)
            return fail("pipe");
        if (dbg_profile(2, 0) || dbg_profile(1, 0)) {
            close(fds[0]);
            close(fds[1]);
            return fail("profile");     /* not root, or no profiler */
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            execvp(argv[2], argv + 2);
            err = errno;
            write(fds[1], &err, sizeof(err));
            _exit(127);
        }
        close(fds[1]);
        if (pid < 0) {
            dbg_profile(0, 0);
            close(fds[0]);
            return fail("fork");
        }
        int st = 0;
        if (read(fds[0], &err, sizeof(err)) != sizeof(err))
            err = 0;
        close(fds[0]);
        waitpid(pid, &st, 0);
        dbg_profile(0, 0);
        if (err) {
            errno = err;
            fail(argv[2]);
            return err == ENOENT ? 127 : 126;
        }
        /* the report, then the command's status */
        status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        sub = "report";
    }
    if (!strcmp(sub, "report")) {
        int fd = open("/proc/profile", O_RDONLY);
        char buf[1024];
        long n;
        if (fd < 0)
            return fail("/proc/profile");
        while ((n = read(fd, buf, sizeof(buf))) > 0)
            write(1, buf, (size_t)n);
        close(fd);
        return status;
    }
    eprintf("usage: profile start [hz] | stop | report | clear | dump [host-path] | run CMD...\n");
    return 2;
}

/* crc32 [file...]: CRC-32 (as zlib/Python's zlib.crc32) and length; stdin without args */
static int crc32_cmd(int argc, char **argv)
{
    static unsigned table[256];
    for (unsigned i = 0; i < 256; i++) {
        unsigned c = i;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    int rc = 0;
    for (int i = argc > 1 ? 1 : 0; i < argc; i++) {
        int fd = argc > 1 ? open(argv[i], O_RDONLY) : 0;
        if (fd < 0) {
            rc = fail(argv[i]);
            continue;
        }
        unsigned crc = 0xffffffffu;
        unsigned long total = 0;
        static unsigned char buf[4096];
        long n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            for (long k = 0; k < n; k++)
                crc = table[(crc ^ buf[k]) & 255] ^ (crc >> 8);
            total += (unsigned long)n;
        }
        printf("%08x %lu%s%s\n", ~crc, total, argc > 1 ? " " : "", argc > 1 ? argv[i] : "");
        if (fd)
            close(fd);
    }
    return rc;
}

/* reboot, poweroff, halt [-f]: ask init to shut down in order (it terminates
   every process, syncs, then restarts through the boot loader or powers off;
   Eunuchs has no halted state, so halt powers off). -f skips init and calls
   reboot(2) at once: the kernel still syncs, but nothing is told to exit. */
static int reboot_main(int argc, char **argv)
{
    int force = 0, rb = !strcmp(prog, "reboot");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f"))
            force = 1;
        else {
            eprintf("usage: %s [-f]\n", prog);
            return 2;
        }
    }
    if (geteuid() != 0) {
        errno = EPERM;
        return fail(prog);
    }
    if (force) {
        reboot(rb ? RB_AUTOBOOT : RB_POWER_OFF);
        return fail(prog);
    }
    sync();
    if (kill(1, rb ? SIGUSR1 : SIGUSR2) < 0)
        return fail("init");
    for (;;)
        pause();                            /* until init's SIGTERM */
}

int main(int argc, char **argv)
{
    prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    int rc = 0;

    if (!strcmp(prog, "head"))
        return head(argc, argv);
    if (!strcmp(prog, "tail"))
        return tail(argc, argv);
    if (!strcmp(prog, "tee"))
        return tee(argc, argv);
    if (!strcmp(prog, "true"))
        return 0;
    if (!strcmp(prog, "false"))
        return 1;
    if (!strcmp(prog, "yes"))
        return yes_main(argc, argv);
    if (!strcmp(prog, "crc32"))
        return crc32_cmd(argc, argv);
    if (!strcmp(prog, "profile"))
        return profile_cmd(argc, argv);
    if (!strcmp(prog, "uname")) {
        printf("Eunuchs 0.1 riscv64\n");
        return 0;
    }
    if (!strcmp(prog, "clear")) {
        printf("\033[H\033[2J");
        return 0;
    }
    if (!strcmp(prog, "dmesg")) {
        const char *path = "/dev/kmsg";
        int fd = open(path, O_RDONLY);
        char buf[1024];
        long n;
        while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0)
            write(1, buf, n);
        return fd < 0 ? fail(path) : 0;
    }
    if (!strcmp(prog, "sleep")) {
        if (argc < 2) {
            eprintf("usage: sleep SECONDS[.fraction]\n");
            return 2;
        }
        char *dot = strchr(argv[1], '.');
        long ms = atoi(argv[1]) * 1000L;
        if (dot) {
            long frac = 0, scale = 100;
            for (char *p = dot + 1; *p >= '0' && *p <= '9' && scale; p++, scale /= 10)
                frac += (*p - '0') * scale;
            ms += frac;
        }
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
        return nanosleep(&ts, 0) < 0;
    }
    if (!strcmp(prog, "date")) {
        static const char *days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char *mons[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug",
                                      "Sep", "Oct", "Nov", "Dec" };
        time_t t = time(0);
        struct tm tm;
        gmtime_r(&t, &tm);
        printf("%s %s %2d %02d:%02d:%02d UTC %d\n", days[tm.tm_wday], mons[tm.tm_mon], tm.tm_mday,
               tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_year + 1900);
        return 0;
    }
    if (!strcmp(prog, "id"))
        return id_main(argc, argv);
    if (!strcmp(prog, "env"))
        return env_main(argc, argv);
    if (!strcmp(prog, "strace")) {
        if (argc < 2) {
            eprintf("usage: strace CMD [ARGS...]   (output goes to the kernel log/console)\n");
            return 2;
        }
        dbg_strace(1);
        execvp(argv[1], argv + 1);
        return fail(argv[1]);
    }
    if (!strcmp(prog, "su")) {
        int uid, gid;
        char home[128];
        const char *who = argc > 1 ? argv[1] : "root";
        char shell[128];
        if (lookup_user(who, &uid, &gid, home, sizeof(home), shell, sizeof(shell)) < 0) {
            eprintf("su: no user %s in /etc/passwd\n", who);
            return 1;
        }
        if (setgid(gid) < 0 || setuid(uid) < 0)
            return fail("setuid (only root may switch users)");
        chdir(home);
        setenv("HOME", home, 1);
        setenv("USER", who, 1);
        setenv("LOGNAME", who, 1);
        setenv("SHELL", shell, 1);
        unsetenv("HISTFILE");
        char *sh[] = { shell, 0 };
        execv(sh[0], sh);
        return fail(shell);
    }
    if (!strcmp(prog, "kill"))
        return kill_main(argc, argv);
    if (!strcmp(prog, "chmod"))
        return chmod_main(argc, argv);
    if (!strcmp(prog, "chown"))
        return chown_main(argc, argv);
    if (!strcmp(prog, "dbg")) {
        const char *op = argc > 1 ? argv[1] : "";
        if (!strcmp(op, "break"))
            dbg_break();
        else if (!strcmp(op, "mark"))
            dbg_mark(argc > 2 ? argv[2] : "mark");
        else if (!strcmp(op, "vm"))
            dbg_vm();
        else if (!strcmp(op, "files"))
            dbg_files();
        else if (!strcmp(op, "ps"))
            dbg_ps();
        else if (!strcmp(op, "fscrash") && argc > 2)
            return dbg_fscrash(argv[2]) < 0 ? fail("fscrash") : 0;
        else {
            eprintf("usage: dbg break | mark TEXT | vm | files | ps | fscrash POINT\n");
            return 2;
        }
        return 0;
    }

    if (!strcmp(prog, "echo")) {
        for (int i = 1; i < argc; i++)
            printf("%s%s", argv[i], i + 1 < argc ? " " : "");
        printf("\n");
    } else if (!strcmp(prog, "mkdir")) {
        int i = 1, parents = 0;
        if (i < argc && !strcmp(argv[i], "-p"))
            parents = 1, i++;
        for (; i < argc; i++)
            if ((parents ? mkdir_p(argv[i]) : mkdir(argv[i], 0755)) < 0)
                rc = fail(argv[i]);
    } else if (!strcmp(prog, "rm")) {
        /* rm [-r] [-f] (also -rf, -fr, -R): -r removes directories and their contents,
           -f ignores missing files */
        int i = 1, recursive = 0, force = 0;
        for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
            if (!strcmp(argv[i], "--")) {
                i++;
                break;
            }
            for (const char *o = argv[i] + 1; *o; o++) {
                if (*o == 'r' || *o == 'R')
                    recursive = 1;
                else if (*o == 'f')
                    force = 1;
                else {
                    eprintf("usage: rm [-rf] FILE...\n");
                    return 2;
                }
            }
        }
        for (; i < argc; i++) {
            if (recursive && !strcmp(argv[i], "/")) {
                eprintf("rm: refusing to remove /\n");
                rc = 1;
                continue;
            }
            if (recursive)
                rc |= rm_tree(argv[i], force);
            else if (unlink(argv[i]) < 0 && !(force && errno == ENOENT))
                rc = fail(argv[i]);
        }
    } else if (!strcmp(prog, "rmdir")) {
        for (int i = 1; i < argc; i++)
            if (rmdir(argv[i]) < 0)
                rc = fail(argv[i]);
    } else if (!strcmp(prog, "touch")) {
        int i = 1, no_create = 0;
        if (i < argc && !strcmp(argv[i], "-c"))
            no_create = 1, i++;
        for (; i < argc; i++) {
            if (utimensat(AT_FDCWD, argv[i], 0, 0) == 0)
                continue;               /* it exists: now it's new */
            if (errno != ENOENT || no_create) {
                if (errno != ENOENT)
                    rc = fail(argv[i]);
                continue;
            }
            int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
            if (fd < 0)
                rc = fail(argv[i]);
            else
                close(fd);
        }
    } else if (!strcmp(prog, "ln")) {
        rc = ln_main(argc, argv);
    } else if (!strcmp(prog, "mv")) {
        rc = mv_main(argc, argv);
    } else if (!strcmp(prog, "reboot") || !strcmp(prog, "poweroff") || !strcmp(prog, "halt")) {
        rc = reboot_main(argc, argv);
    } else if (!strcmp(prog, "cp")) {
        rc = cp_main(argc, argv);
    } else if (!strcmp(prog, "wc")) {
        rc = wc_main(argc, argv);
    } else if (!strcmp(prog, "stat")) {
        for (int i = 1; i < argc; i++) {
            struct stat st;
            if (lstat(argv[i], &st) < 0) {
                rc = fail(argv[i]);
                continue;
            }
            printf("%s: inode %u, %s, %lu bytes, %lu blocks, %u links, mode %o", argv[i],
                   st.st_ino, S_ISDIR(st.st_mode) ? "directory" : S_ISCHR(st.st_mode) ? "device"
                   : S_ISLNK(st.st_mode) ? "symbolic link" : "file",
                   (unsigned long)st.st_size, (unsigned long)st.st_blocks, st.st_nlink,
                   st.st_mode & 07777);
            if (S_ISLNK(st.st_mode)) {
                char target[PATH_MAX];
                long n = readlink(argv[i], target, sizeof(target) - 1);
                if (n >= 0)
                    printf(" -> %.*s", (int)n, target);
            }
            putchar('\n');
        }
    } else {
        eprintf("eutils: unknown tool '%s'\n", prog);
        return 2;
    }
    return rc;
}
