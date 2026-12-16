/*
 * login: the accounts programs, one setuid-root binary linked as
 *
 *   login [-p] [-h host] [-f user] [user]     sign in; start the user's shell
 *   su [-] [-l] [-c command] [-s shell] [user]   become another user
 *   passwd [-d | -l | -u | -S] [user]          change (or delete, lock,
 *                                                unlock, show) a password
 *   useradd [-m|-M] [-u uid] [-g group] [-G groups] [-d home] [-s shell]
 *           [-c comment] user
 *   userdel [-r] user
 *   groupadd [-g gid] group
 *   groupdel group
 *   who [-H] [-q] [-b] [am i]                  who is logged in
 *   users                                      their names
 *   w                                          and what they are doing
 *   last [-n N] [user...]                      the login history
 *
 * Accounts are in /etc/passwd (name:x:uid:gid:comment:home:shell), the
 * password hashes in /etc/shadow (root only; SHA-256 crypt, "$5$"), the
 * groups in /etc/group. An empty hash means no password; one that starts
 * with ! is locked. The files are rewritten whole: a new copy, then rename.
 *
 * Who is logged in is in /var/run/utmp (login adds the record; init, or
 * rshd, marks it dead when the session ends) and the history in
 * /var/log/wtmp.
 *
 * Privileges: login, su and passwd use root's to read /etc/shadow and to
 * become the user; useradd, userdel, groupadd and groupdel are for root
 * (the real user id must be 0); who, users, w and last give them up first.
 */
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

static const char *prog;

/* ---- the account files ---- */

struct lines {
    char **v;
    int n;
};

/* The file's lines (without newlines); an absent file has none. */
static int read_lines(const char *path, struct lines *l)
{
    l->v = 0;
    l->n = 0;
    FILE *f = fopen(path, "re");
    if (!f)
        return errno == ENOENT ? 0 : -1;
    char *line = 0;
    size_t cap = 0;
    long len;
    while ((len = getline(&line, &cap, f)) > 0) {
        if (line[len - 1] == '\n')
            line[--len] = 0;
        l->v = realloc(l->v, sizeof(char *) * (size_t)(l->n + 1));
        l->v[l->n++] = strdup(line);
    }
    free(line);
    fclose(f);
    return 0;
}

static void add_line(struct lines *l, const char *s)
{
    l->v = realloc(l->v, sizeof(char *) * (size_t)(l->n + 1));
    l->v[l->n++] = strdup(s);
}

/* PATH's new contents, written to PATH.new and renamed over it. */
static int write_lines(const char *path, const struct lines *l, int mode)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        eprintf("%s: %s: %s\n", prog, tmp, strerror(errno));
        return -1;
    }
    fchmod(fd, mode);                   /* (whatever the umask) */
    int ok = 1;
    for (int i = 0; i < l->n && ok; i++) {
        size_t n = strlen(l->v[i]);
        ok = write(fd, l->v[i], n) == (long)n && write(fd, "\n", 1) == 1;
    }
    ok = ok && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, path) < 0) {
        eprintf("%s: cannot write %s: %s\n", prog, path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* The line whose first field is NAME, or -1. */
static int find_line(const struct lines *l, const char *name)
{
    size_t n = strlen(name);
    for (int i = 0; i < l->n; i++)
        if (!strncmp(l->v[i], name, n) && l->v[i][n] == ':')
            return i;
    return -1;
}

/* Field K (from 0) of a colon-separated line, copied into BUF. */
static char *field(const char *line, int k, char *buf, size_t size)
{
    for (; k > 0 && line; k--)
        if ((line = strchr(line, ':')))
            line++;
    if (!line)
        line = "";
    size_t n = strcspn(line, ":");
    if (n >= size)
        n = size - 1;
    memcpy(buf, line, n);
    buf[n] = 0;
    return buf;
}

static long today(void)
{
    return (long)(time(0) / 86400);
}

/* USER's password hash (static), from /etc/shadow, or /etc/passwd's second
   field when that is not "x". NULL: no such user. */
static const char *hash_of(const char *user)
{
    static char h[160];
    struct passwd *pw = getpwnam(user);
    if (!pw)
        return 0;
    if (strcmp(pw->pw_passwd, "x") != 0) {
        snprintf(h, sizeof(h), "%s", pw->pw_passwd);
        return h;
    }
    struct spwd *sp = getspnam(user);
    snprintf(h, sizeof(h), "%s", sp ? sp->sp_pwdp : "!");   /* (x but no shadow line: locked) */
    return h;
}

/* Does PASSWORD match HASH? (A locked hash never does.) */
static int matches(const char *password, const char *hash)
{
    if (!hash || hash[0] == '!' || hash[0] == '*')
        return 0;
    if (!hash[0])
        return !password || !password[0];
    const char *c = crypt(password ? password : "", hash);
    return c && !strcmp(c, hash);
}

/* Set USER's shadow hash (making the line if there is none). */
static int set_hash(const char *user, const char *hash)
{
    struct lines sh;
    if (read_lines("/etc/shadow", &sh) < 0) {
        eprintf("%s: /etc/shadow: %s\n", prog, strerror(errno));
        return -1;
    }
    char line[512];
    int i = find_line(&sh, user);
    if (i < 0) {
        snprintf(line, sizeof(line), "%s:%s:%ld:0:99999:7:::", user, hash, today());
        add_line(&sh, line);
    } else {
        char rest[256];
        const char *p = strchr(sh.v[i], ':');
        p = p ? strchr(p + 1, ':') : 0;  /* after the hash: lastchg and the rest */
        snprintf(rest, sizeof(rest), "%s", p ? p + 1 : "");
        char *q = strchr(rest, ':');     /* replace lastchg */
        snprintf(line, sizeof(line), "%s:%s:%ld%s%s", user, hash, today(), q ? "" : ":0:99999:7:::",
                 q ? q : "");
        free(sh.v[i]);
        sh.v[i] = strdup(line);
    }
    /* /etc/passwd keeps "x": the hash is in /etc/shadow */
    struct lines pw;
    if (read_lines("/etc/passwd", &pw) == 0 && (i = find_line(&pw, user)) >= 0) {
        char pf[160];
        if (strcmp(field(pw.v[i], 1, pf, sizeof(pf)), "x") != 0) {
            char *c = strchr(pw.v[i], ':'), *d = c ? strchr(c + 1, ':') : 0;
            if (c && d) {
                snprintf(line, sizeof(line), "%.*s:x%s", (int)(c - pw.v[i]), pw.v[i], d);
                free(pw.v[i]);
                pw.v[i] = strdup(line);
                if (write_lines("/etc/passwd", &pw, 0644) < 0)
                    return -1;
            }
        }
    }
    return write_lines("/etc/shadow", &sh, 0600);
}

/* ---- terminals and times ---- */

static const char *line_of(int fd)
{
    char *t = ttyname(fd);
    if (!t)
        return 0;
    return !strncmp(t, "/dev/", 5) ? t + 5 : t;
}

static char *when(long t, char *buf, size_t size)
{
    static const char *const days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    snprintf(buf, size, "%s %s %2d %02d:%02d", days[tm.tm_wday % 7], months[tm.tm_mon % 12], tm.tm_mday,
             tm.tm_hour, tm.tm_min);
    return buf;
}

static char *hhmm(long t, char *buf, size_t size)
{
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    snprintf(buf, size, "%02d:%02d", tm.tm_hour, tm.tm_min);
    return buf;
}

/* A terminal left in raw mode by the last session is made usable again. */
static void sane_tty(int fd)
{
    struct termios t;
    if (tcgetattr(fd, &t) < 0)
        return;
    t.c_lflag |= ICANON | ECHO | ECHOE | ECHOK | ISIG | IEXTEN;
    t.c_iflag |= ICRNL;
    t.c_oflag |= OPOST | ONLCR;
    tcsetattr(fd, TCSANOW, &t);
}

static char *ask(const char *prompt, char *buf, size_t size)
{
    fputs(prompt, stdout);
    fflush(stdout);
    if (!fgets(buf, (int)size, stdin))
        return 0;
    buf[strcspn(buf, "\r\n")] = 0;
    return buf;
}

/* ---- starting a session ---- */

struct account {
    char name[32], home[128], shell[128];
    uid_t uid;
    gid_t gid;
};

static int account(const char *name, struct account *a)
{
    struct passwd *pw = getpwnam(name);
    if (!pw)
        return -1;
    snprintf(a->name, sizeof(a->name), "%s", pw->pw_name);
    snprintf(a->home, sizeof(a->home), "%s", *pw->pw_dir ? pw->pw_dir : "/");
    snprintf(a->shell, sizeof(a->shell), "%s", *pw->pw_shell ? pw->pw_shell : "/bin/esh");
    a->uid = pw->pw_uid;
    a->gid = pw->pw_gid;
    return 0;
}

static int become(const struct account *a)
{
    if (initgroups(a->name, a->gid) < 0 || setgid(a->gid) < 0 || setuid(a->uid) < 0) {
        eprintf("%s: cannot become %s: %s\n", prog, a->name, strerror(errno));
        return -1;
    }
    return 0;
}

/* A login environment: TERM (and PATH) kept, the rest from the account. */
static void login_env(void)
{
    char term[64], path[256];
    const char *t = getenv("TERM"), *p = getenv("PATH");
    snprintf(term, sizeof(term), "%s", t ? t : "");
    snprintf(path, sizeof(path), "%s", p ? p : "/bin");
    environ[0] = 0;                     /* (clearenv) */
    if (*term)
        setenv("TERM", term, 1);
    setenv("PATH", path, 1);
}

static void account_env(const struct account *a)
{
    setenv("HOME", a->home, 1);
    setenv("SHELL", a->shell, 1);
    setenv("USER", a->name, 1);
    setenv("LOGNAME", a->name, 1);
}

static void exec_shell(const struct account *a, int login, const char *command)
{
    char arg0[64];
    const char *base = strrchr(a->shell, '/');
    base = base ? base + 1 : a->shell;
    snprintf(arg0, sizeof(arg0), "%s%s", login ? "-" : "", base);
    if (command)
        execl(a->shell, arg0, "-c", command, (char *)0);
    else
        execl(a->shell, arg0, (char *)0);
    eprintf("%s: cannot run %s: %s\n", prog, a->shell, strerror(errno));
    exit(127);
}

static void cat(const char *path)
{
    int fd = open(path, O_RDONLY);
    char buf[512];
    long n;
    while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0)
        write(1, buf, (size_t)n);
    if (fd >= 0)
        close(fd);
}

/* The time and line of USER's last login (from wtmp), or 0. */
static long last_login(const char *user, char *line, size_t size)
{
    int fd = open(WTMP_FILE, O_RDONLY);
    if (fd < 0)
        return 0;
    struct utmp u;
    long t = 0;
    while (read(fd, &u, sizeof(u)) == (long)sizeof(u))
        if (u.ut_type == USER_PROCESS && !strncmp(u.ut_user, user, UT_NAMESIZE)) {
            t = u.ut_time;
            snprintf(line, size, "%.*s", UT_LINESIZE, u.ut_line);
        }
    close(fd);
    return t;
}

static int login_main(int argc, char **argv)
{
    const char *user = 0, *host = 0;
    int preauth = 0, keep_env = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-p")) {
            keep_env = 1;
        } else if (!strcmp(argv[i], "-h") && i + 1 < argc) {
            host = argv[++i];
        } else if (!strcmp(argv[i], "-f") && i + 1 < argc) {
            user = argv[++i];
            preauth = 1;
        } else {
            eprintf("usage: login [-p] [-h host] [-f user] [user]\n");
            return 2;
        }
    }
    if ((preauth || host) && getuid() != 0) {
        eprintf("login: -f and -h are for root\n");
        return 1;
    }
    if (!user && i < argc)
        user = argv[i];
    sane_tty(0);

    char name[64], hostname[64];
    if (gethostname(hostname, sizeof(hostname)) < 0)
        snprintf(hostname, sizeof(hostname), "eunuchs");
    struct account a;
    int ok = 0;
    for (int tries = 0; tries < 3 && !ok; tries++) {
        if (!user) {
            char prompt[96];
            snprintf(prompt, sizeof(prompt), "%s login: ", hostname);
            if (!ask(prompt, name, sizeof(name)))
                return 1;
            if (!name[0]) {
                tries--;
                continue;
            }
            user = name;
        }
        int known = account(user, &a) == 0;
        if (preauth) {
            ok = known;
        } else {
            const char *h = known ? hash_of(user) : 0;
            if (h && !h[0]) {
                ok = 1;                 /* no password */
            } else {
                char *pw = getpass("Password: ");
                ok = known && matches(pw, h);
                if (pw)
                    memset(pw, 0, strlen(pw));
            }
        }
        if (!ok) {
            sleep(1);
            printf("Login incorrect\n");
            if (preauth)
                return 1;
            user = 0;
        }
    }
    if (!ok)
        return 1;
    if (a.uid != 0 && access("/etc/nologin", F_OK) == 0) {
        cat("/etc/nologin");
        return 1;
    }

    /* who is on: utmp, and the history in wtmp */
    char lastline[UT_LINESIZE + 1] = "";
    long lastt = last_login(a.name, lastline, sizeof(lastline));
    struct utmp u;
    memset(&u, 0, sizeof(u));
    u.ut_type = USER_PROCESS;
    u.ut_pid = getpid();
    const char *line = line_of(0);
    if (line)
        snprintf(u.ut_line, sizeof(u.ut_line), "%s", line);
    else                                /* (rshd: no terminal) */
        snprintf(u.ut_line, sizeof(u.ut_line), "net%d", (int)getpid());
    snprintf(u.ut_user, sizeof(u.ut_user), "%s", a.name);
    snprintf(u.ut_host, sizeof(u.ut_host), "%s", host ? host : "");
    u.ut_time = (long)time(0);
    setutent();
    pututline(&u);
    endutent();
    updwtmp(WTMP_FILE, &u);

    if (line && !strncmp(line, "ttyp", 4)) {   /* a pseudo-terminal: the user's now */
        char tty[32];
        snprintf(tty, sizeof(tty), "/dev/%s", line);
        chown(tty, a.uid, a.gid);
        chmod(tty, 0620);
    }
    if (become(&a) < 0)
        return 1;
    if (chdir(a.home) < 0) {
        printf("No home directory %s; logging in with HOME=/\n", a.home);
        snprintf(a.home, sizeof(a.home), "/");
        chdir("/");
    }
    if (!keep_env)
        login_env();
    account_env(&a);
    if (access(".hushlogin", F_OK) != 0) {
        char t[32];
        if (lastt)
            printf("Last login: %s on %s\n", when(lastt, t, sizeof(t)), lastline);
        fflush(stdout);
        cat("/etc/motd");
    }
    fflush(stdout);
    exec_shell(&a, 1, 0);
    return 127;
}

/* ---- su ---- */

static int su_main(int argc, char **argv)
{
    int login = 0;
    const char *command = 0, *shell = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-") || !strcmp(argv[i], "-l") || !strcmp(argv[i], "--login")) {
            login = 1;
        } else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            command = argv[++i];
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            shell = argv[++i];
        } else {
            eprintf("usage: su [-] [-l] [-c command] [-s shell] [user]\n");
            return 2;
        }
    }
    const char *who = i < argc ? argv[i] : "root";
    struct account a;
    if (account(who, &a) < 0) {
        eprintf("su: no user %s in /etc/passwd\n", who);
        return 1;
    }
    if (getuid() != 0) {
        const char *h = hash_of(who);
        int ok = h && !h[0];
        if (!ok) {
            char *pw = getpass("Password: ");
            ok = matches(pw, h);
            if (pw)
                memset(pw, 0, strlen(pw));
        }
        if (!ok) {
            sleep(1);
            eprintf("su: Authentication failure\n");
            return 1;
        }
        if (shell) {
            eprintf("su: only root may choose the shell\n");
            return 1;
        }
    }
    if (shell)
        snprintf(a.shell, sizeof(a.shell), "%s", shell);
    if (become(&a) < 0)
        return 1;
    if (login)
        login_env();
    account_env(&a);
    unsetenv("HISTFILE");
    if (chdir(a.home) < 0)
        chdir("/");
    exec_shell(&a, login, command);
    return 127;
}

/* ---- passwd ---- */

static const char *my_name(void)
{
    static char n[32];
    struct passwd *pw = getpwuid(getuid());
    if (!pw)
        return 0;
    snprintf(n, sizeof(n), "%s", pw->pw_name);
    return n;
}

static int passwd_main(int argc, char **argv)
{
    char op = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strchr("dluS", argv[i][1]) && !argv[i][2]) {
            op = argv[i][1];
        } else {
            eprintf("usage: passwd [-d | -l | -u | -S] [user]\n");
            return 2;
        }
    }
    const char *me = my_name();
    const char *user = i < argc ? argv[i] : me;
    if (!user || !getpwnam(user)) {
        eprintf("passwd: no user %s\n", user ? user : "with this uid");
        return 1;
    }
    int root = getuid() == 0;
    if (!root && (strcmp(user, me) != 0 || (op && op != 'S'))) {
        eprintf("passwd: only root may change %s\n", op ? "that" : "another user's password");
        return 1;
    }
    const char *h = hash_of(user);
    char cur[160];
    snprintf(cur, sizeof(cur), "%s", h ? h : "!");

    if (op == 'S') {
        struct spwd *sp = getspnam(user);
        long d = sp ? sp->sp_lstchg : -1;
        char date[16] = "-";
        if (d >= 0) {
            time_t t = (time_t)d * 86400;
            struct tm tm;
            gmtime_r(&t, &tm);
            snprintf(date, sizeof(date), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
        }
        printf("%s %s %s\n", user, cur[0] == '!' || cur[0] == '*' ? "L" : cur[0] ? "P" : "NP", date);
        return 0;
    }
    if (op == 'd')
        return set_hash(user, "") < 0;
    if (op == 'l' || op == 'u') {
        char n[170];
        if (op == 'l')
            snprintf(n, sizeof(n), "%s%s", cur[0] == '!' ? "" : "!", cur);
        else
            snprintf(n, sizeof(n), "%s", cur[0] == '!' ? cur + 1 : cur);
        if (op == 'u' && !n[0]) {
            eprintf("passwd: unlocking %s would leave no password (use -d for that)\n", user);
            return 1;
        }
        return set_hash(user, n) < 0;
    }

    printf("Changing password for %s.\n", user);
    fflush(stdout);
    if (!root && cur[0]) {
        char *old = getpass("Current password: ");
        int ok = matches(old, cur);
        if (old)
            memset(old, 0, strlen(old));
        if (!ok) {
            sleep(1);
            eprintf("passwd: Authentication failure\n");
            return 1;
        }
    }
    char first[128];
    char *p = getpass("New password: ");
    if (!p || !*p) {
        eprintf("passwd: password unchanged\n");
        return 1;
    }
    snprintf(first, sizeof(first), "%s", p);
    p = getpass("Retype new password: ");
    if (!p || strcmp(p, first) != 0) {
        memset(first, 0, sizeof(first));
        eprintf("passwd: the passwords do not match; password unchanged\n");
        return 1;
    }
    const char *hash = crypt(first, crypt_gensalt_sha256());
    memset(first, 0, sizeof(first));
    memset(p, 0, strlen(p));
    if (!hash || set_hash(user, hash) < 0)
        return 1;
    printf("passwd: password updated\n");
    return 0;
}

/* ---- useradd, userdel, groupadd, groupdel ---- */

static int root_only(void)
{
    if (getuid() != 0) {
        eprintf("%s: only root may add or remove users and groups\n", prog);
        return -1;
    }
    setuid(0);
    return 0;
}

static int good_name(const char *s)
{
    if (!*s || strlen(s) > 31 || !(*s == '_' || (*s >= 'a' && *s <= 'z')))
        return 0;
    for (; *s; s++)
        if (!(*s == '_' || *s == '-' || (*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9')))
            return 0;
    return 1;
}

/* The first free id from 1000 in field 2 of the file's lines. */
static int free_id(const struct lines *l, int want)
{
    for (int id = want;; id++) {
        int used = 0;
        char b[16];
        for (int i = 0; i < l->n && !used; i++)
            used = atoi(field(l->v[i], 2, b, sizeof(b))) == id;
        if (!used)
            return id;
    }
}

static int group_id(const struct lines *gr, const char *g)
{
    char b[16];
    int i = find_line(gr, g);
    if (i >= 0)
        return atoi(field(gr->v[i], 2, b, sizeof(b)));
    if (*g >= '0' && *g <= '9')
        for (i = 0; i < gr->n; i++)
            if (atoi(field(gr->v[i], 2, b, sizeof(b))) == atoi(g))
                return atoi(g);
    return -1;
}

/* Add USER to group line I's member list. */
static void add_member(struct lines *gr, int i, const char *user)
{
    char *l = gr->v[i];
    size_t n = strlen(l);
    char *s = malloc(n + strlen(user) + 2);
    sprintf(s, "%s%s%s", l, l[n - 1] == ':' ? "" : ",", user);
    free(l);
    gr->v[i] = s;
}

/* Take USER out of every group's member list. */
static void drop_member(struct lines *gr, const char *user)
{
    for (int i = 0; i < gr->n; i++) {
        char *l = gr->v[i], *m = l;
        for (int k = 0; k < 3 && m; k++)
            if ((m = strchr(m, ':')))
                m++;
        if (!m)
            continue;
        char out[1024];
        size_t o = (size_t)(m - l);
        memcpy(out, l, o);
        int first = 1;
        char *save, *tok, *list = strdup(m);
        for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(0, ",", &save)) {
            if (!strcmp(tok, user))
                continue;
            o += (size_t)snprintf(out + o, sizeof(out) - o, "%s%s", first ? "" : ",", tok);
            first = 0;
        }
        out[o < sizeof(out) ? o : sizeof(out) - 1] = 0;
        free(list);
        free(gr->v[i]);
        gr->v[i] = strdup(out);
    }
}

static int rm_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            char sub[512];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            rm_tree(sub);
        }
        if (d)
            closedir(d);
        return rmdir(path);
    }
    return unlink(path);
}

static int useradd_main(int argc, char **argv)
{
    if (root_only() < 0)
        return 1;
    int make_home = 1, uid = -1;
    const char *group = 0, *groups = 0, *home = 0, *shell = "/bin/esh", *comment = "";
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *o = argv[i], *v = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(o, "-m") || !strcmp(o, "-M")) {  /* -m (the default) makes the home, -M not */
            make_home = o[1] == 'm';
            continue;
        }
        if (!v || strlen(o) != 2 || !strchr("ugGdsc", o[1])) {
            eprintf("usage: useradd [-m|-M] [-u uid] [-g group] [-G groups] [-d home] [-s shell] "
                    "[-c comment] user\n");
            return 2;
        }
        i++;
        switch (o[1]) {
        case 'u': uid = atoi(v); break;
        case 'g': group = v; break;
        case 'G': groups = v; break;
        case 'd': home = v; break;
        case 's': shell = v; break;
        case 'c': comment = v; break;
        }
    }
    if (i + 1 != argc || !good_name(argv[i])) {
        eprintf("useradd: give one user name (lower-case letters, digits, _ and -)\n");
        return 2;
    }
    const char *user = argv[i];
    struct lines pw, sh, gr;
    if (read_lines("/etc/passwd", &pw) < 0 || read_lines("/etc/shadow", &sh) < 0 ||
        read_lines("/etc/group", &gr) < 0) {
        eprintf("useradd: cannot read the account files: %s\n", strerror(errno));
        return 1;
    }
    if (find_line(&pw, user) >= 0) {
        eprintf("useradd: user %s exists\n", user);
        return 1;
    }
    if (uid < 0)
        uid = free_id(&pw, 1000);
    char b[16];
    for (int k = 0; k < pw.n; k++)
        if (atoi(field(pw.v[k], 2, b, sizeof(b))) == uid) {
            eprintf("useradd: uid %d is taken\n", uid);
            return 1;
        }
    int gid;
    if (group) {
        if ((gid = group_id(&gr, group)) < 0) {
            eprintf("useradd: no group %s\n", group);
            return 1;
        }
    } else {                            /* a group of its own, named after it */
        if (find_line(&gr, user) >= 0) {
            eprintf("useradd: group %s exists (use -g)\n", user);
            return 1;
        }
        gid = free_id(&gr, uid);
        char gl[96];
        snprintf(gl, sizeof(gl), "%s:x:%d:", user, gid);
        add_line(&gr, gl);
    }
    if (groups) {
        char *list = strdup(groups), *save, *g;
        for (g = strtok_r(list, ",", &save); g; g = strtok_r(0, ",", &save)) {
            int k = find_line(&gr, g);
            if (k < 0) {
                eprintf("useradd: no group %s\n", g);
                return 1;
            }
            add_member(&gr, k, user);
        }
        free(list);
    }
    char h[160], line[512];
    if (!home) {
        snprintf(h, sizeof(h), "/home/%s", user);
        home = h;
    }
    snprintf(line, sizeof(line), "%s:x:%d:%d:%s:%s:%s", user, uid, gid, comment, home, shell);
    add_line(&pw, line);
    snprintf(line, sizeof(line), "%s:!:%ld:0:99999:7:::", user, today());  /* locked until passwd */
    add_line(&sh, line);
    if (write_lines("/etc/group", &gr, 0644) < 0 || write_lines("/etc/shadow", &sh, 0600) < 0 ||
        write_lines("/etc/passwd", &pw, 0644) < 0)
        return 1;
    if (make_home) {
        if (mkdir(home, 0755) < 0 && errno != EEXIST) {
            eprintf("useradd: cannot make %s: %s\n", home, strerror(errno));
            return 1;
        }
        chown(home, uid, gid);
    }
    return 0;
}

static int userdel_main(int argc, char **argv)
{
    if (root_only() < 0)
        return 1;
    int remove = argc == 3 && !strcmp(argv[1], "-r");
    if (argc != 2 + remove) {
        eprintf("usage: userdel [-r] user\n");
        return 2;
    }
    const char *user = argv[1 + remove];
    struct lines pw, sh, gr;
    read_lines("/etc/passwd", &pw);
    read_lines("/etc/shadow", &sh);
    read_lines("/etc/group", &gr);
    int i = find_line(&pw, user);
    if (i < 0) {
        eprintf("userdel: no user %s\n", user);
        return 1;
    }
    char b[160], home[160];
    if (atoi(field(pw.v[i], 2, b, sizeof(b))) == 0) {
        eprintf("userdel: not removing %s: uid 0\n", user);
        return 1;
    }
    int gid = atoi(field(pw.v[i], 3, b, sizeof(b)));
    field(pw.v[i], 5, home, sizeof(home));
    memmove(pw.v + i, pw.v + i + 1, sizeof(char *) * (size_t)(pw.n - i - 1));
    pw.n--;
    if ((i = find_line(&sh, user)) >= 0) {
        memmove(sh.v + i, sh.v + i + 1, sizeof(char *) * (size_t)(sh.n - i - 1));
        sh.n--;
    }
    drop_member(&gr, user);
    int g = find_line(&gr, user);       /* its own group goes too, if no one else has it */
    if (g >= 0 && atoi(field(gr.v[g], 2, b, sizeof(b))) == gid && !*field(gr.v[g], 3, b, sizeof(b))) {
        int used = 0;
        for (int k = 0; k < pw.n && !used; k++)
            used = atoi(field(pw.v[k], 3, b, sizeof(b))) == gid;
        if (!used) {
            memmove(gr.v + g, gr.v + g + 1, sizeof(char *) * (size_t)(gr.n - g - 1));
            gr.n--;
        }
    }
    if (write_lines("/etc/passwd", &pw, 0644) < 0 || write_lines("/etc/shadow", &sh, 0600) < 0 ||
        write_lines("/etc/group", &gr, 0644) < 0)
        return 1;
    if (remove && strcmp(home, "/") != 0 && rm_tree(home) < 0 && errno != ENOENT) {
        eprintf("userdel: cannot remove %s: %s\n", home, strerror(errno));
        return 1;
    }
    return 0;
}

static int groupadd_main(int argc, char **argv)
{
    if (root_only() < 0)
        return 1;
    int gid = -1, i = 1;
    if (argc > 2 && !strcmp(argv[1], "-g")) {
        gid = atoi(argv[2]);
        i = 3;
    }
    if (i + 1 != argc || !good_name(argv[i])) {
        eprintf("usage: groupadd [-g gid] group\n");
        return 2;
    }
    struct lines gr;
    read_lines("/etc/group", &gr);
    if (find_line(&gr, argv[i]) >= 0) {
        eprintf("groupadd: group %s exists\n", argv[i]);
        return 1;
    }
    if (gid < 0)
        gid = free_id(&gr, 1000);
    else if (free_id(&gr, gid) != gid) {
        eprintf("groupadd: gid %d is taken\n", gid);
        return 1;
    }
    char line[96];
    snprintf(line, sizeof(line), "%s:x:%d:", argv[i], gid);
    add_line(&gr, line);
    return write_lines("/etc/group", &gr, 0644) < 0;
}

static int groupdel_main(int argc, char **argv)
{
    if (root_only() < 0)
        return 1;
    if (argc != 2) {
        eprintf("usage: groupdel group\n");
        return 2;
    }
    struct lines gr, pw;
    read_lines("/etc/group", &gr);
    read_lines("/etc/passwd", &pw);
    int i = find_line(&gr, argv[1]);
    if (i < 0) {
        eprintf("groupdel: no group %s\n", argv[1]);
        return 1;
    }
    char b[16], n[32];
    int gid = atoi(field(gr.v[i], 2, b, sizeof(b)));
    for (int k = 0; k < pw.n; k++)
        if (atoi(field(pw.v[k], 3, b, sizeof(b))) == gid) {
            eprintf("groupdel: it is %s's group\n", field(pw.v[k], 0, n, sizeof(n)));
            return 1;
        }
    memmove(gr.v + i, gr.v + i + 1, sizeof(char *) * (size_t)(gr.n - i - 1));
    gr.n--;
    return write_lines("/etc/group", &gr, 0644) < 0;
}

/* ---- who, users, w, last ---- */

static int drop_privileges(void)
{
    return setgid(getgid()) < 0 || setuid(getuid()) < 0 ? -1 : 0;
}

static int who_main(int argc, char **argv)
{
    int header = 0, quick = 0, boot = 0, me = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-H")) header = 1;
        else if (!strcmp(argv[i], "-q")) quick = 1;
        else if (!strcmp(argv[i], "-b")) boot = 1;
        else if (!strcmp(argv[i], "-m") || (!strcmp(argv[i], "am") && i + 1 < argc)) me = 1, i += argv[i][0] == 'a';
        else {
            eprintf("usage: who [-H] [-q] [-b] [am i]\n");
            return 2;
        }
    }
    const char *mine = line_of(0);
    struct utmp *u;
    char t[32];
    int n = 0;
    if (header && !quick && !boot)
        printf("%-10s %-12s %-16s %s\n", "NAME", "LINE", "TIME", "FROM");
    setutent();
    while ((u = getutent())) {
        if (boot) {
            if (u->ut_type == BOOT_TIME)
                printf("%-10s %-12s %s\n", "", "system boot", when(u->ut_time, t, sizeof(t)));
            continue;
        }
        if (u->ut_type != USER_PROCESS || (kill(u->ut_pid, 0) < 0 && errno == ESRCH))
            continue;
        if (me && (!mine || strncmp(u->ut_line, mine, UT_LINESIZE) != 0))
            continue;
        if (quick) {
            printf("%s%.*s", n ? " " : "", UT_NAMESIZE, u->ut_user);
        } else {
            printf("%-10.*s %-12.*s %s", UT_NAMESIZE, u->ut_user, UT_LINESIZE, u->ut_line,
                   when(u->ut_time, t, sizeof(t)));
            if (u->ut_host[0])
                printf(" (%.*s)", UT_HOSTSIZE, u->ut_host);
            printf("\n");
        }
        n++;
    }
    endutent();
    if (quick)
        printf("%s# users=%d\n", n ? "\n" : "", n);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int users_main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        eprintf("usage: users\n");
        return 2;
    }
    char *names[64];
    int n = 0;
    struct utmp *u;
    setutent();
    while ((u = getutent()) && n < 64)
        if (u->ut_type == USER_PROCESS && !(kill(u->ut_pid, 0) < 0 && errno == ESRCH))
            names[n++] = strndup(u->ut_user, UT_NAMESIZE);
    endutent();
    qsort(names, (size_t)n, sizeof(char *), cmp_str);
    for (int i = 0; i < n; i++)
        printf("%s%s", i ? " " : "", names[i]);
    printf("\n");
    return 0;
}

/* /proc/PID/status's value for KEY, or -1. */
static long status_field(int pid, const char *key)
{
    char path[64], line[256];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    FILE *f = fopen(path, "re");
    long v = -1;
    size_t k = strlen(key);
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, key, k) && line[k] == ' ') {
            v = atol(line + k + 1);
            break;
        }
    if (f)
        fclose(f);
    return v;
}

/* What session SID is running: the command line of its newest process. */
static void session_what(int sid, char *out, size_t size)
{
    snprintf(out, size, "-");
    DIR *d = opendir("/proc");
    struct dirent *e;
    int best = 0;
    while (d && (e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 0 || pid < best || status_field(pid, "sid") != sid)
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;
        long n = read(fd, out, size - 1);
        close(fd);
        if (n <= 0)
            continue;
        out[n] = 0;
        for (long i = 0; i < n - 1; i++)
            if (!out[i])
                out[i] = ' ';
        best = pid;
    }
    if (d)
        closedir(d);
}

static int w_main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        eprintf("usage: w\n");
        return 2;
    }
    double up = 0, l1 = 0, l5 = 0, l15 = 0;
    FILE *f = fopen("/proc/uptime", "re");
    if (f) {
        fscanf(f, "%lf", &up);
        fclose(f);
    }
    if ((f = fopen("/proc/loadavg", "re"))) {
        fscanf(f, "%lf %lf %lf", &l1, &l5, &l15);
        fclose(f);
    }
    int n = 0;
    struct utmp *u;
    setutent();
    while ((u = getutent()))
        n += u->ut_type == USER_PROCESS && !(kill(u->ut_pid, 0) < 0 && errno == ESRCH);
    long s = (long)up;
    char now[16];
    printf(" %s up ", hhmm((long)time(0), now, sizeof(now)));
    if (s >= 86400)
        printf("%ld day%s, ", s / 86400, s / 86400 == 1 ? "" : "s");
    printf("%2ld:%02ld,  %d user%s,  load average: %.2f, %.2f, %.2f\n", s % 86400 / 3600, s % 3600 / 60,
           n, n == 1 ? "" : "s", l1, l5, l15);
    printf("%-10s %-10s %-16s %-6s %s\n", "USER", "TTY", "FROM", "LOGIN@", "WHAT");
    setutent();
    while ((u = getutent())) {
        if (u->ut_type != USER_PROCESS || (kill(u->ut_pid, 0) < 0 && errno == ESRCH))
            continue;
        char what[96], t[16];
        session_what(u->ut_pid, what, sizeof(what));
        printf("%-10.*s %-10.*s %-16.*s %-6s %s\n", UT_NAMESIZE, u->ut_user, UT_LINESIZE, u->ut_line,
               UT_HOSTSIZE, u->ut_host[0] ? u->ut_host : "-", hhmm(u->ut_time, t, sizeof(t)), what);
    }
    endutent();
    return 0;
}

static int last_main(int argc, char **argv)
{
    long max = -1;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc)
            max = atol(argv[++i]);
        else if (argv[i][1] >= '0' && argv[i][1] <= '9')
            max = atol(argv[i] + 1);
        else {
            eprintf("usage: last [-n N] [user...]\n");
            return 2;
        }
    }
    int fd = open(WTMP_FILE, O_RDONLY);
    if (fd < 0) {
        eprintf("last: %s: %s\n", WTMP_FILE, strerror(errno));
        return 1;
    }
    struct utmp *v = 0;
    long n = 0;
    struct utmp u;
    while (read(fd, &u, sizeof(u)) == (long)sizeof(u)) {
        v = realloc(v, sizeof(u) * (size_t)(n + 1));
        v[n++] = u;
    }
    close(fd);
    long shown = 0;
    char t1[32], t2[32];
    for (long k = n - 1; k >= 0 && (max < 0 || shown < max); k--) {
        struct utmp *e = &v[k];
        if (e->ut_type == BOOT_TIME) {
            if (i == argc) {
                printf("%-10s %-12s %-16s %s\n", "reboot", "system boot", "", when(e->ut_time, t1, sizeof(t1)));
                shown++;
            }
            continue;
        }
        if (e->ut_type != USER_PROCESS)
            continue;
        int want = i == argc;
        for (int a = i; a < argc && !want; a++)
            want = !strncmp(e->ut_user, argv[a], UT_NAMESIZE);
        if (!want)
            continue;
        /* the end: the next record for the same line, or a reboot or shutdown */
        long end = -1;
        int how = 0;                    /* 0 still on, 1 logout, 2 crash (rebooted), 3 shut down */
        for (long j = k + 1; j < n; j++) {
            if (v[j].ut_type == BOOT_TIME) {
                how = 2, end = v[j].ut_time;
                break;
            }
            if (v[j].ut_type == SHUTDOWN_TIME) {
                how = 3, end = v[j].ut_time;
                break;
            }
            if (!strncmp(v[j].ut_line, e->ut_line, UT_LINESIZE) &&
                (v[j].ut_type == DEAD_PROCESS || v[j].ut_type == USER_PROCESS)) {
                how = 1, end = v[j].ut_time;
                break;
            }
        }
        printf("%-10.*s %-12.*s %-16.*s %s ", UT_NAMESIZE, e->ut_user, UT_LINESIZE, e->ut_line,
               UT_HOSTSIZE, e->ut_host, when(e->ut_time, t1, sizeof(t1)));
        if (how == 0) {
            printf("  still logged in\n");
        } else {
            long d = end - e->ut_time;
            if (d < 0)
                d = 0;
            printf("- %s ", how == 2 ? "crash" : how == 3 ? "down " : hhmm(end, t2, sizeof(t2)));
            if (d >= 86400)
                printf("(%ld+%02ld:%02ld)\n", d / 86400, d % 86400 / 3600, d % 3600 / 60);
            else
                printf(" (%02ld:%02ld)\n", d / 3600, d % 3600 / 60);
        }
        shown++;
    }
    printf("\nwtmp begins %s\n", n ? when(v[0].ut_time, t1, sizeof(t1)) : "(empty)");
    free(v);
    return 0;
}

int main(int argc, char **argv)
{
    prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (*prog == '-')
        prog++;
    if (!strcmp(prog, "login")) return login_main(argc, argv);
    if (!strcmp(prog, "su")) return su_main(argc, argv);
    if (!strcmp(prog, "passwd")) return passwd_main(argc, argv);
    if (!strcmp(prog, "useradd")) return useradd_main(argc, argv);
    if (!strcmp(prog, "userdel")) return userdel_main(argc, argv);
    if (!strcmp(prog, "groupadd")) return groupadd_main(argc, argv);
    if (!strcmp(prog, "groupdel")) return groupdel_main(argc, argv);
    if (drop_privileges() < 0) {
        eprintf("%s: cannot give up privileges\n", prog);
        return 1;
    }
    if (!strcmp(prog, "who")) return who_main(argc, argv);
    if (!strcmp(prog, "users")) return users_main(argc, argv);
    if (!strcmp(prog, "w")) return w_main(argc, argv);
    if (!strcmp(prog, "last")) return last_main(argc, argv);
    eprintf("login: run me as one of: login su passwd useradd userdel groupadd groupdel "
            "who users w last\n");
    return 2;
}
