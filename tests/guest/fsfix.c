/*
 * Checks for kernel file system and exec behaviour (make test, stage
 * "kernel fs fixes"): compiled on the guest with tcc from the 9p share.
 *
 *   fsfix          the checks that run as root; prints FSFIX PASS or the failures
 *   fsfix access   as a user, setuid root: access() uses the real ids
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uapi/syscall.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            printf("FAIL line %d: %s (errno %d)\n", __LINE__, #cond, errno);    \
            failures++;                                                         \
        }                                                                       \
    } while (0)

static unsigned long long ctime_of(const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0)
        return 0;
    return (unsigned long long)st.st_ctim.tv_sec * 1000000000ULL + st.st_ctim.tv_nsec;
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    write(fd, text, strlen(text));
    close(fd);
}

/* O_NONBLOCK: pipes and the terminal say EAGAIN instead of waiting */
static void nonblock(void)
{
    int p[2];
    char buf[64];
    CHECK(pipe2(p, O_NONBLOCK) == 0);
    errno = 0;
    CHECK(read(p[0], buf, sizeof(buf)) == -1 && errno == EAGAIN);
    long total = 0, n;
    while ((n = write(p[1], "0123456789abcdef", 16)) > 0)
        total += n;
    CHECK(n == -1 && errno == EAGAIN && total == 4096);
    CHECK(read(p[0], buf, 10) == 10);
    errno = 0;
    CHECK(write(p[1], "0123456789abcdef", 16) == -1 && errno == EAGAIN);    /* atomic: no room for 16 */
    CHECK(write(p[1], "0123456789", 10) == 10);
    close(p[0]);
    close(p[1]);

    CHECK(pipe(p) == 0);
    CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0 && (fcntl(p[0], F_GETFL) & O_NONBLOCK));
    errno = 0;
    CHECK(read(p[0], buf, sizeof(buf)) == -1 && errno == EAGAIN);
    close(p[1]);
    CHECK(read(p[0], buf, sizeof(buf)) == 0);                               /* EOF still EOF */
    close(p[0]);

    int t = open("/dev/console", O_RDONLY | O_NONBLOCK);
    CHECK(t >= 0);
    errno = 0;
    CHECK(read(t, buf, sizeof(buf)) == -1 && errno == EAGAIN);
    close(t);
}

/* names of the longest length (59) come back whole; tiny getdents64 buffers: EINVAL */
static void dirents(void)
{
    char name[64], path[96];
    memset(name, 'n', 59);
    name[59] = 0;
    mkdir("/tmp/fsfix-d", 0755);
    snprintf(path, sizeof(path), "/tmp/fsfix-d/%s", name);
    put(path, "x");
    DIR *d = opendir("/tmp/fsfix-d");
    struct dirent *de;
    int found = 0;
    while (d && (de = readdir(d)) != NULL)
        if (!strcmp(de->d_name, name))
            found = 1;
    if (d)
        closedir(d);
    CHECK(found);
    int fd = open("/tmp/fsfix-d", O_RDONLY | O_DIRECTORY);
    CHECK(__syscall(SYS_getdents64, fd, (long)name, 10, 0, 0, 0) == -EINVAL);
    close(fd);
    unlink(path);
    rmdir("/tmp/fsfix-d");
}

/* getcwd from more than 64 levels down */
static void deep_cwd(void)
{
    char want[256] = "/tmp/fsfix-deep", got[256];
    mkdir(want, 0755);
    chdir(want);
    for (int i = 0; i < 70; i++) {
        mkdir("d", 0755);
        chdir("d");
        strcat(want, "/d");
    }
    CHECK(getcwd(got, sizeof(got)) && !strcmp(got, want));
    CHECK(!getcwd(got, 20) && errno == ERANGE);
    chdir("/");
}

/* ctime: every status change */
static void ctimes(void)
{
    unsigned long long t;
    put("/tmp/fsfix-c", "x");
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    CHECK(chmod("/tmp/fsfix-c", 0600) == 0 && ctime_of("/tmp/fsfix-c") > t);
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    CHECK(chown("/tmp/fsfix-c", 1000, 1000) == 0 && ctime_of("/tmp/fsfix-c") > t);
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    int fd = open("/tmp/fsfix-c", O_WRONLY | O_APPEND);
    CHECK(write(fd, "y", 1) == 1 && ctime_of("/tmp/fsfix-c") > t);
    close(fd);
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    CHECK(link("/tmp/fsfix-c", "/tmp/fsfix-c2") == 0 && ctime_of("/tmp/fsfix-c") > t);
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    CHECK(unlink("/tmp/fsfix-c2") == 0 && ctime_of("/tmp/fsfix-c") > t);
    t = ctime_of("/tmp/fsfix-c"); usleep(10000);
    CHECK(rename("/tmp/fsfix-c", "/tmp/fsfix-c3") == 0 && ctime_of("/tmp/fsfix-c3") > t);
    unlink("/tmp/fsfix-c3");
}

/* #! scripts: interpreter, optional argument, script path, then the arguments */
static int run(const char *path, char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        char *env[] = { "PATH=/bin", 0 };
        execve(path, argv, env);
        _exit(errno == ENOEXEC ? 100 : 101);
    }
    int st;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void scripts(void)
{
    put("/tmp/fsfix-sh", "#!/bin/sh\nfor a in \"$0\" \"$@\"; do echo \"sh arg: $a\"; done\nexit 7\n");
    put("/tmp/fsfix-awk", "#!/bin/awk -f\nBEGIN { print \"awk arg:\", ARGV[1]; exit 8 }\n");
    put("/tmp/fsfix-junk", "just some text\n");
    put("/tmp/fsfix-nested", "#!/tmp/fsfix-sh\n");
    put("/tmp/fsfix-noint", "#!/no/such/interpreter\n");
    char *a1[] = { "fsfix-sh", "one", "two", 0 };
    CHECK(run("/tmp/fsfix-sh", a1) == 7);
    char *a2[] = { "fsfix-awk", "three", 0 };
    CHECK(run("/tmp/fsfix-awk", a2) == 8);
    char *a3[] = { "x", 0 };
    CHECK(run("/tmp/fsfix-junk", a3) == 100);
    CHECK(run("/tmp/fsfix-nested", a3) == 100);
    CHECK(run("/tmp/fsfix-noint", a3) == 101);
}

static void misc(void)
{
    struct stat st;
    /* fstat of a socket */
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(s >= 0 && fstat(s, &st) == 0 && S_ISSOCK(st.st_mode));
    close(s);
    /* dup3: O_CLOEXEC is its only flag, and the two descriptors must differ */
    CHECK(__syscall(SYS_dup3, 1, 9, 04000, 0, 0, 0) == -EINVAL);
    CHECK(__syscall(SYS_dup3, 1, 1, 0, 0, 0, 0) == -EINVAL);
    CHECK(__syscall(SYS_dup3, 1, 9, O_CLOEXEC, 0, 0, 0) == 9 && close(9) == 0);
    /* mount over / and rmdir / */
    CHECK(mount("proc", "/", "proc", 0, 0) == -1 && errno == EBUSY);
    CHECK(rmdir("/") == -1 && errno == EBUSY);
    /* symbolic links: a target of PATH_MAX bytes or more is too long */
    char target[400];
    memset(target, 't', sizeof(target) - 1);
    target[sizeof(target) - 1] = 0;
    CHECK(symlink(target, "/tmp/fsfix-l") == -1 && errno == ENAMETOOLONG);
    target[255] = 0;
    CHECK(symlink(target, "/tmp/fsfix-l") == 0 && unlink("/tmp/fsfix-l") == 0);
    /* a trailing slash: a directory, or a link to one */
    CHECK(stat("/etc/passwd/", &st) == -1 && errno == ENOTDIR);
    CHECK(open("/etc/passwd/", O_RDONLY) == -1 && errno == ENOTDIR);
    CHECK(symlink("/tmp", "/tmp/fsfix-dl") == 0);
    CHECK(lstat("/tmp/fsfix-dl", &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(lstat("/tmp/fsfix-dl/", &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(unlink("/tmp/fsfix-dl/") == -1 && errno == EISDIR);
    CHECK(unlink("/tmp/fsfix-dl") == 0);
    put("/tmp/fsfix-f", "x");
    CHECK(unlink("/tmp/fsfix-f/") == -1 && errno == ENOTDIR);
    CHECK(rename("/tmp/fsfix-f", "/tmp/fsfix-g/") == -1 && errno == ENOTDIR);
    CHECK(open("/tmp/fsfix-new/", O_WRONLY | O_CREAT, 0644) == -1 && errno == EISDIR);
    CHECK(mkdir("/tmp/fsfix-nd/", 0755) == 0 && rmdir("/tmp/fsfix-nd/") == 0);
    unlink("/tmp/fsfix-f");
}

/* setuid root, run by a user: access() answers for the real user */
static int access_check(void)
{
    CHECK(getuid() != 0 && geteuid() == 0);
    CHECK(access("/tmp/fsfix-secret", R_OK) == -1 && errno == EACCES);
    int fd = open("/tmp/fsfix-secret", O_RDONLY);       /* the effective id may */
    CHECK(fd >= 0);
    close(fd);
    CHECK(access("/tmp/fsfix-secret", F_OK) == 0);
    CHECK(access("/tmp/fsfix-secret", 8) == -1 && errno == EINVAL);
    printf("FSFIX ACCESS %s\n", failures ? "FAILED" : "PASSED");
    return failures != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "access"))
        return access_check();
    nonblock();
    dirents();
    deep_cwd();
    ctimes();
    scripts();
    misc();
    if (failures)
        printf("FSFIX: %d FAILED\n", failures);
    else
        printf("FSFIX ALL %s\n", "PASSED");
    return failures != 0;
}
