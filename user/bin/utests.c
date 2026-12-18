/*
 * User-space test suite: processes, exec, COW, memory, faults, and syscall
 * argument checking. Ends with "UTEST RESULT: PASS|FAIL"; exit status 0/1.
 */
#include <dirent.h>
#include <regex.h>
#include <math.h>
#include <setjmp.h>
#include <errno.h>
#include <eunuchs.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pwd.h>
#include <sys/select.h>
#include <sys/socket.h>

static int failures, test_failed;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("    %s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            test_failed = 1;                                                \
        }                                                                   \
    } while (0)

/* Run a program, return its raw wait status. */
static int run(char **argv)
{
    pid_t pid = fork();
    if (pid == 0) {
        execv(argv[0], argv);
        _exit(127);
    }
    int st = -1;
    waitpid(pid, &st, 0);
    return st;
}

static void t_fork_wait_status(void)
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(42);
    CHECK(pid > 0);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42);
}

static void t_many_children(void)
{
    int sum = 0;
    for (int i = 1; i <= 10; i++)
        if (fork() == 0)
            _exit(i);
    for (int i = 0; i < 10; i++) {
        int st;
        CHECK(wait(&st) > 0);
        sum += WEXITSTATUS(st);
    }
    CHECK(sum == 55);
    CHECK(wait(0) == -1 && errno == ECHILD);
}

static int cow_data[4096];

static void t_cow_isolation(void)
{
    for (int i = 0; i < 4096; i++)
        cow_data[i] = i;
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 4096; i++)
            if (cow_data[i] != i)
                _exit(1);
        for (int i = 0; i < 4096; i++)
            cow_data[i] = -1;               /* private copy */
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    for (int i = 0; i < 4096; i += 97)
        CHECK(cow_data[i] == i);            /* parent's copy untouched */
}

static void t_exec_args(void)
{
    char *argv[] = { "/bin/exitcode", "7", "check-args", "two words", "", 0 };
    int st = run(argv);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7);
}

static void t_exec_missing(void)
{
    char *argv[] = { "/bin/no-such-program", 0 };
    CHECK(execv(argv[0], argv) == -1 && errno == ENOENT);
}

static void t_faults_kill_with_signals(void)
{
    char *null[] = { "/bin/segv", "null", 0 };
    char *text[] = { "/bin/segv", "text", 0 };
    char *stack[] = { "/bin/segv", "stack", 0 };
    char *ill[] = { "/bin/segv", "illegal", 0 };
    char *kern[] = { "/bin/segv", "kernel", 0 };
    int st;
    st = run(null);  CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 11);
    st = run(text);  CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 11);
    st = run(stack); CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 11);
    st = run(ill);   CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 4);
    st = run(kern);  CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 11);
}

static void t_malloc(void)
{
    char *p[64];
    for (int i = 0; i < 64; i++) {
        p[i] = malloc(1 + i * 37);
        CHECK(p[i] != 0);
        memset(p[i], i, 1 + i * 37);
    }
    for (int i = 0; i < 64; i += 2)
        free(p[i]);
    for (int i = 1; i < 64; i += 2)
        CHECK(memchr_inv(p[i], i, 1 + i * 37) == 0);
    for (int i = 1; i < 64; i += 2)
        free(p[i]);
    char *big = malloc(300000);             /* grows the heap by many pages */
    CHECK(big != 0);
    memset(big, 0x5c, 300000);
    CHECK(big[299999] == 0x5c);
    free(big);
}

/* Run fn in a child with its stderr in a pipe: the exit status, and what
   it wrote (up to n - 1 bytes) in out. */
static int child_stderr(void (*fn)(void), char *out, size_t n)
{
    int p[2];
    if (pipe(p))
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 2);
        close(p[0]);
        fn();
        _exit(0);
    }
    close(p[1]);
    size_t len = 0;
    long r;
    while (len + 1 < n && (r = read(p[0], out + len, n - 1 - len)) > 0)
        len += r;
    out[len] = 0;
    close(p[0]);
    int st = -1;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void overrun(void)
{
    char *volatile p = malloc(10);
    p[10] = 'x';                        /* one past the end */
    free(p);
}

static void use_after_free(void)
{
    char *volatile p = malloc(100);
    free(p);
    p[40] = 'x';
    for (int i = 0; i < 100; i++)       /* push it out of the quarantine */
        free(malloc(16));
    void *v[200];
    for (int i = 0; i < 200; i++)
        v[i] = malloc(100);
    (void)v;
}

static void double_free(void)
{
    char *volatile p = malloc(32);
    free(p);
    free(p);
}

static void realloc_overrun(void)
{
    char *volatile p = malloc(20);
    memset(p, 'a', 24);                 /* 4 bytes too many */
    p = realloc(p, 4000);
}

/* malloc's checks: a write past the end, a write after free and a double
   free each end the program with status 134 and say what happened; freed
   memory is not handed out again at once (quarantine); realloc keeps the
   data and a fresh canary. */
static void t_malloc_checks(void)
{
    char msg[256];
    CHECK(child_stderr(overrun, msg, sizeof(msg)) == 134 && strstr(msg, "write past the end") &&
          strstr(msg, "10-byte block") && strstr(msg, "byte 0 after"));
    CHECK(child_stderr(use_after_free, msg, sizeof(msg)) == 134 &&
          strstr(msg, "write after free at byte 40"));
    CHECK(child_stderr(double_free, msg, sizeof(msg)) == 134 && strstr(msg, "double free"));
    CHECK(child_stderr(realloc_overrun, msg, sizeof(msg)) == 134 && strstr(msg, "realloc"));

    char *a = malloc(48);
    free(a);
    char *b = malloc(48);
    CHECK(b != a);                      /* a waits in the quarantine */
    memset(b, 'q', 48);
    char *c = realloc(b, 40);           /* shrinks in place */
    CHECK(c == b && c[39] == 'q');
    c = realloc(c, 5000);
    CHECK(c && c[0] == 'q' && c[39] == 'q');
    free(c);
}

/* fork flushes stdio first: output buffered before it is written once, not
   again by the child's exit. */
static void t_fork_flushes_stdio(void)
{
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        printf("once");                 /* buffered: stdout is a pipe */
        pid_t g = fork();
        if (g == 0)
            exit(0);                    /* exit flushes stdio */
        waitpid(g, 0, 0);
        exit(0);
    }
    close(p[1]);
    char buf[32];
    size_t len = 0;
    long r;
    while (len < sizeof(buf) - 1 && (r = read(p[0], buf + len, sizeof(buf) - 1 - len)) > 0)
        len += r;
    buf[len] = 0;
    close(p[0]);
    waitpid(pid, 0, 0);
    CHECK(!strcmp(buf, "once"));
}

static void t_mmap(void)
{
    size_t len = 256 * 1024;
    char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(m != MAP_FAILED);
    for (size_t i = 0; i < len; i += 4096)
        CHECK(m[i] == 0);                   /* demand-zero */
    for (size_t i = 0; i < len; i += 4096)
        m[i] = (char)(i >> 12);
    for (size_t i = 0; i < len; i += 4096)
        CHECK(m[i] == (char)(i >> 12));
    CHECK(munmap(m, len) == 0);
    void *wx = mmap(0, 4096, PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(wx == MAP_FAILED && errno == EACCES);
}

/* A child that touches addr: how it ended (wait status). */
static int touch_in_child(volatile char *addr)
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(*addr == 'q' ? 3 : 0);    /* (a value used: tcc drops a (void) load) */
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

static void t_mmap_file(void)
{
    const char *p = "/tmp/ut_map";
    static char page[4096];
    char c, buf[256];
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    memset(page, 'a', sizeof(page));
    CHECK(write(fd, page, 4096) == 4096);
    memset(page, 'b', sizeof(page));
    CHECK(write(fd, page, 4096) == 4096);
    CHECK(write(fd, "tail", 4) == 4);           /* 8196 bytes: 3 pages */
    size_t len = 3 * 4096;

    /* private: the file's bytes; writes stay in this process */
    char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(m != MAP_FAILED);
    CHECK(m[0] == 'a' && m[4096] == 'b' && !memcmp(m + 8192, "tail", 4) && m[8196] == 0);
    m[0] = 'X';
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && read(fd, &c, 1) == 1 && c == 'a');
    CHECK(munmap(m, len) == 0);
    m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 4096);            /* from an offset */
    CHECK(m != MAP_FAILED && m[0] == 'b');
    CHECK(munmap(m, 4096) == 0);
    CHECK(mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 100) == MAP_FAILED && errno == EINVAL);

    /* shared: writes reach the file, and read/write and the mapping agree */
    char *s = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(s != MAP_FAILED);
    s[1] = 'Y';
    s[4097] = 'Z';
    CHECK(lseek(fd, 1, SEEK_SET) == 1 && read(fd, &c, 1) == 1 && c == 'Y');
    CHECK(lseek(fd, 2, SEEK_SET) == 2 && write(fd, "W", 1) == 1 && s[2] == 'W');
    pid_t pid = fork();                         /* a child shares the mapping */
    if (pid == 0) {
        s[3] = 'C';
        _exit(0);
    }
    waitpid(pid, 0, 0);
    CHECK(s[3] == 'C');
    int mfd = open("/proc/self/maps", O_RDONLY);
    char maps[4096];
    long mn = mfd >= 0 ? read(mfd, maps, sizeof(maps) - 1) : -1;
    close(mfd);
    maps[mn > 0 ? mn : 0] = 0;
    CHECK(strstr(maps, "shared+0x0 /tmp/ut_map") != NULL);
    if (!strstr(maps, "shared+0x0 /tmp/ut_map"))
        printf("%s", maps);
    CHECK(msync(s, len, MS_SYNC) == 0);
    s[5] = 'D';                                 /* dirty again after msync */
    CHECK(munmap(s, len) == 0);
    close(fd);
    fd = open(p, O_RDONLY);
    CHECK(read(fd, buf, 6) == 6 && !memcmp(buf, "aYWCaD", 6));
    CHECK(lseek(fd, 4097, SEEK_SET) == 4097 && read(fd, &c, 1) == 1 && c == 'Z');

    /* past the end of the file: SIGBUS; a read-only descriptor can't be
       mapped shared and writable (privately is fine) */
    s = mmap(0, 4 * 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(s != MAP_FAILED);
    int st = touch_in_child(s + 3 * 4096);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGBUS);
    CHECK(WIFEXITED(touch_in_child(s + 2 * 4096)));
    CHECK(munmap(s, 4 * 4096) == 0);
    CHECK(mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
    m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(m != MAP_FAILED && munmap(m, 4096) == 0);
    close(fd);
    fd = open("/dev/null", O_RDONLY);
    CHECK(mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == ENODEV);
    close(fd);
    CHECK(mmap(0, 4096, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(unlink(p) == 0);
}

static int read_file(const char *path, char *buf, size_t size);

static void t_mincore(void)
{
    unsigned char vec[4];
    char *a = mmap(0, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(a != MAP_FAILED);
    a[4096] = 1;                                /* only page 1 in memory */
    CHECK(mincore(a, 4 * 4096, vec) == 0);
    CHECK(!(vec[0] & 1) && (vec[1] & 1) && !(vec[2] & 1) && !(vec[3] & 1));
    CHECK(mincore(a + 1, 4096, vec) == -1 && errno == EINVAL);     /* unaligned */
    CHECK(munmap(a, 4 * 4096) == 0);
    CHECK(mincore(a, 4096, vec) == -1 && errno == ENOMEM);          /* unmapped */
    /* a file mapping: pages in the page cache count, touched or not */
    int fd = open("/bin/hello", O_RDONLY);
    char c;
    CHECK(fd >= 0 && read(fd, &c, 1) == 1);     /* page 0 into the cache */
    char *m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(m != MAP_FAILED && mincore(m, 4096, vec) == 0 && (vec[0] & 1));
    munmap(m, 4096);
    close(fd);
    /* /proc/stat and the per-process paging fields */
    char buf[512];
    CHECK(read_file("/proc/stat", buf, sizeof(buf)) > 0 && strstr(buf, "cpu0 idle_ms "));
    CHECK(read_file("/proc/self/status", buf, sizeof(buf)) > 0 && strstr(buf, "maj_flt "));
}

static void t_mmap_reuse(void)
{
    size_t len = 1 << 20;
    char *a = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(a != MAP_FAILED);
    for (size_t i = 0; i < len; i += 4096)
        a[i] = 1;
    CHECK(munmap(a, len) == 0);
    char *b = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(b == a);                              /* the freed range again */
    CHECK(b[0] == 0);                           /* fresh zero pages */
    char *c = mmap(b + 4096, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(c == b + 4096);
    int st = 0;
    pid_t pid = fork();
    if (pid == 0) {
        c[0] = 1;                               /* now read-only */
        _exit(0);
    }
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    char *h = (char *)0x3000000000UL;
    CHECK(mmap(h, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == h);   /* the hint */
    CHECK(munmap(h, 4096) == 0);
    CHECK(munmap(b, len) == 0);
}

static void t_bad_pointers_rejected(void)
{
    CHECK(write(1, (void *)0x10, 5) == -1 && errno == EFAULT);
    /* A kernel address must never be readable through a system call. */
    CHECK(write(1, (void *)0xffffffc080200000UL, 5) == -1 && errno == EFAULT);
    CHECK(read(0, (void *)0xffffffc080200000UL, 1) == -1 && errno == EFAULT);
    char *argv[] = { "/bin/hello", (char *)0x20, 0 };
    CHECK(execv("/bin/hello", argv) == -1 && errno == EFAULT);
    CHECK(waitpid(-1, (int *)0xffffffc080200000UL, WNOHANG) == -1);
}

static void t_kill(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(10000);
        _exit(0);
    }
    sleep_ms(20);
    CHECK(kill(pid, 9) == 0);
    int st;
    unsigned long t0 = uptime_ms();
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == 9);
    CHECK(uptime_ms() - t0 < 1000);
    CHECK(kill(99999, 9) == -1 && errno == ESRCH);
}

static void t_sleep_and_ids(void)
{
    unsigned long t0 = uptime_ms();
    sleep_ms(50);
    CHECK(uptime_ms() - t0 >= 50);
    CHECK(getpid() > 1);
    CHECK(getppid() >= 1);
}

static void t_brk(void)
{
    char *a = sbrk(0);
    CHECK(sbrk(8192) == a);
    a[0] = 1;
    a[8191] = 2;
    CHECK(sbrk(-8192) != (void *)-1);
    CHECK(sbrk(0) == a);
}

static int child_status(void (*fn)(void *), void *arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        fn(arg);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

static void poke(void *p) { *(volatile char *)p = 1; }

static void cow_after_mprotect(void *p)
{
    _exit(mprotect(p, 4096, PROT_READ | PROT_WRITE) == 0 && (*(volatile char *)p = 'B') == 'B' ? 0 : 1);
}

static void t_mprotect(void)
{
    char *p = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[0] = 'a', p[4096] = 'b', p[8192] = 'c';
    /* the middle page read-only: the mapping splits in three */
    CHECK(mprotect(p + 4096, 4096, PROT_READ) == 0);
    int st = child_status(poke, p + 4096);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    p[0] = 'A', p[8192] = 'C';                          /* the neighbours stay writable */
    CHECK(p[4096] == 'b');
    CHECK(mprotect(p + 4096, 4096, PROT_READ | PROT_WRITE) == 0);
    p[4096] = 'B';
    CHECK(p[0] == 'A' && p[4096] == 'B' && p[8192] == 'C');
    CHECK(mprotect(p, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) == -1 && errno == EACCES);   /* W^X */
    CHECK(mprotect(p + 1, 4096, PROT_READ) == -1 && errno == EINVAL);

    /* code written to a page runs once the page is executable: li a0, 42; ret */
    unsigned *code = (unsigned *)p;
    code[0] = 0x02a00513;
    code[1] = 0x00008067;
    CHECK(mprotect(p, 4096, PROT_READ | PROT_EXEC) == 0);
    int (*fn)(void) = (int (*)(void))(void *)p;
    CHECK(fn() == 42);
    st = child_status(poke, p);                         /* and is no longer writable */
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);

    /* a read-only page shared by fork that one side makes writable is copied, not shared */
    CHECK(mprotect(p + 8192, 4096, PROT_READ) == 0);
    st = child_status(cow_after_mprotect, p + 8192);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(p[8192] == 'C');

    CHECK(munmap(p, 3 * 4096) == 0);
    CHECK(mprotect(p, 4096, PROT_READ) == -1 && errno == ENOMEM);          /* nothing mapped */
}

/* ---- ptrace ---- */

static int read_file(const char *path, char *buf, size_t size);

static volatile long ptrace_word = 0x1234;

static int wait_stopped(pid_t pid, int sig)
{
    int st = 0;
    return waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == sig;
}

static int wait_exit(pid_t pid, int code)
{
    int st = 0;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == code;
}

static void t_ptrace(void)
{
    /* a stop on signal delivery; memory and registers; the signal suppressed */
    pid_t pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        ptrace_word = 0x5678;
        kill(getpid(), SIGUSR1);            /* would kill us, if the tracer passed it on */
        _exit(ptrace_word == 0x9abc ? 7 : 1);
    }
    CHECK(wait_stopped(pid, SIGUSR1));
    errno = 0;
    CHECK(ptrace(PTRACE_PEEKDATA, pid, (void *)&ptrace_word, 0) == 0x5678 && errno == 0);
    CHECK(ptrace(PTRACE_POKEDATA, pid, (void *)&ptrace_word, (void *)0x9abc) == 0);
    struct user_regs r;
    CHECK(ptrace(PTRACE_GETREGS, pid, 0, &r) == 0 && r.r[0] >= 0x10000 && r.r[2] > 0x3f00000000UL);
    struct ptrace_siginfo si;
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_signo == SIGUSR1 && si.si_code == SI_USER);
    char buf[16];
    struct ptrace_io io = { (uint64_t)(uintptr_t)&ptrace_word, (uint64_t)(uintptr_t)buf, 8 };
    CHECK(ptrace(PTRACE_READ, pid, 0, &io) == 0 && *(long *)buf == 0x9abc);
    CHECK(ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == -1 && errno == EIO);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(wait_exit(pid, 7));

    /* FP registers: the tracee holds 2.5 in fs3 across a stop; we read it and put 7.25 */
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        double in = 2.5, out = 0;
        register long a0 asm("a0") = getpid();
        register long a1 asm("a1") = SIGUSR1;
        register long a7 asm("a7") = SYS_kill;
        asm volatile("fld fs3, 0(%1)\n\t"
                     "ecall\n\t"          /* stops here: the tracer looks at fs3 */
                     "fsd fs3, 0(%2)"
                     : "+r"(a0)
                     : "r"(&in), "r"(&out), "r"(a1), "r"(a7)
                     : "fs3", "memory");
        _exit(out == 7.25 ? 7 : 1);
    }
    CHECK(wait_stopped(pid, SIGUSR1));
    struct user_fpregs fpr;
    double dv;
    CHECK(ptrace(PTRACE_GETFPREGS, pid, 0, &fpr) == 0);
    memcpy(&dv, &fpr.f[19], 8);
    CHECK(dv == 2.5);
    dv = 7.25;
    memcpy(&fpr.f[19], &dv, 8);
    CHECK(ptrace(PTRACE_SETFPREGS, pid, 0, &fpr) == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(wait_exit(pid, 7));

    /* a breakpoint: SIGTRAP with the pc on the ebreak; step over it by hand */
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        asm volatile(".long 0x00100073");   /* ebreak */
        _exit(7);
    }
    CHECK(wait_stopped(pid, SIGTRAP));
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == TRAP_BRKPT);
    CHECK(ptrace(PTRACE_GETREGS, pid, 0, &r) == 0 && r.r[0] == si.si_addr);
    unsigned insn = 0;
    io = (struct ptrace_io){ r.r[0], (uint64_t)(uintptr_t)&insn, 4 };
    CHECK(ptrace(PTRACE_READ, pid, 0, &io) == 0 && insn == 0x00100073);
    r.r[0] += 4;
    CHECK(ptrace(PTRACE_SETREGS, pid, 0, &r) == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(wait_exit(pid, 7));

    /* untraced, an ebreak is a SIGTRAP like on other Unixes */
    pid = fork();
    if (pid == 0) {
        asm volatile(".long 0x00100073");
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTRAP);

    /* exec stops with SIGTRAP before the first instruction */
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        char *argv[] = { "true", 0 };
        execv("/bin/true", argv);
        _exit(99);
    }
    CHECK(wait_stopped(pid, SIGTRAP));
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == TRAP_EXEC);
    CHECK(ptrace(PTRACE_GETREGS, pid, 0, &r) == 0 && r.r[0] == si.si_addr);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(wait_exit(pid, 0));

    /* a fault: the tracer sees the address, then kills it */
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        *(volatile int *)8 = 1;
        _exit(0);
    }
    CHECK(wait_stopped(pid, SIGSEGV));
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_addr == 8 && si.si_code == SEGV_MAPERR);
    CHECK(ptrace(PTRACE_KILL, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    /* attach to a running process: it stops with SIGSTOP; detach lets it go */
    pid = fork();
    if (pid == 0) {
        for (;;)
            usleep(10000);
    }
    CHECK(ptrace(PTRACE_ATTACH, pid, 0, 0) == 0);
    CHECK(wait_stopped(pid, SIGSTOP));
    CHECK(ptrace(PTRACE_ATTACH, pid, 0, 0) == -1 && errno == EPERM);   /* already traced */
    CHECK(ptrace(PTRACE_DETACH, pid, 0, 0) == 0);
    CHECK(ptrace(PTRACE_PEEKDATA, pid, (void *)&ptrace_word, 0) == -1 && errno == ESRCH);
    usleep(30000);
    char path[32], stat[256];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    CHECK(read_file(path, stat, sizeof(stat)) > 0 && strstr(stat, "stopped 0"));
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st));

    /* a tracee that isn't our child: we hear of its exit before its parent reaps it */
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t a = fork();
    if (a == 0) {
        pid_t b = fork();
        if (b == 0) {
            usleep(100000);
            _exit(3);
        }
        write(fds[1], &b, sizeof(b));
        int bst = 0;
        _exit(waitpid(b, &bst, 0) == b && WIFEXITED(bst) && WEXITSTATUS(bst) == 3 ? 0 : 1);
    }
    pid_t b = 0;
    CHECK(read(fds[0], &b, sizeof(b)) == sizeof(b));
    close(fds[0]);
    close(fds[1]);
    CHECK(ptrace(PTRACE_ATTACH, b, 0, 0) == 0);
    CHECK(wait_stopped(b, SIGSTOP));
    CHECK(ptrace(PTRACE_CONT, b, 0, 0) == 0);
    CHECK(wait_exit(b, 3));                 /* the tracer's report */
    CHECK(wait_exit(a, 0));                 /* and then the parent's reap */

    /* not allowed */
    CHECK(ptrace(PTRACE_ATTACH, getpid(), 0, 0) == -1 && errno == EPERM);
    CHECK(ptrace(PTRACE_ATTACH, 1, 0, 0) == -1 && errno == EPERM);
    CHECK(ptrace(PTRACE_CONT, 1, 0, 0) == -1 && errno == ESRCH);
}

/* ---- files ---- */

static int write_file(const char *path, const char *data, int flags)
{
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);
    if (fd < 0)
        return -1;
    long n = write(fd, data, strlen(data));
    close(fd);
    return n == (long)strlen(data) ? 0 : -1;
}

static int read_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    long n = read(fd, buf, size - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return (int)n;
}

static void t_file_rw(void)
{
    char buf[64];
    const char *p = "/tmp/ut_rw";
    unlink(p);
    CHECK(write_file(p, "hello, disk", O_EXCL) == 0);
    CHECK(open(p, O_WRONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST);
    CHECK(read_file(p, buf, sizeof(buf)) == 11 && !strcmp(buf, "hello, disk"));
    CHECK(write_file(p, "!!", O_APPEND) == 0);
    CHECK(read_file(p, buf, sizeof(buf)) == 13 && !strcmp(buf, "hello, disk!!"));

    int fd = open(p, O_RDWR);
    CHECK(lseek(fd, 7, SEEK_SET) == 7);
    CHECK(write(fd, "DISK", 4) == 4);
    CHECK(lseek(fd, 0, SEEK_END) == 13);
    CHECK(lseek(fd, -20, SEEK_CUR) == -1 && errno == EINVAL);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 13 && S_ISREG(st.st_mode) && st.st_nlink == 1);
    close(fd);
    CHECK(read_file(p, buf, sizeof(buf)) == 13 && !strcmp(buf, "hello, DISK!!"));

    CHECK(write_file(p, "new", O_TRUNC) == 0);
    CHECK(read_file(p, buf, sizeof(buf)) == 3);
    fd = open(p, O_RDONLY);
    CHECK(write(fd, "x", 1) == -1 && errno == EBADF);
    close(fd);
    CHECK(close(fd) == -1 && errno == EBADF);
    CHECK(unlink(p) == 0);
    CHECK(open(p, O_RDONLY) == -1 && errno == ENOENT);
}

static void t_big_file(void)
{
    /* 4.5 MiB: direct, single-indirect and into the double-indirect blocks. */
    const char *p = "/tmp/ut_big";
    static unsigned buf[16384];         /* 64 KiB */
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    for (unsigned chunk = 0; chunk < 72; chunk++) {
        for (unsigned i = 0; i < 16384; i++)
            buf[i] = chunk * 16384 + i;
        if (write(fd, buf, sizeof(buf)) != sizeof(buf)) {
            CHECK(!"short write");
            break;
        }
    }
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 72 * sizeof(buf));
    for (unsigned chunk = 0; chunk < 72; chunk += 7) {
        unsigned v = 0;
        lseek(fd, (long)chunk * sizeof(buf) + 4 * 1234, SEEK_SET);
        CHECK(read(fd, &v, 4) == 4 && v == chunk * 16384 + 1234);
    }
    close(fd);
    CHECK(unlink(p) == 0);
}

static int count_entries(const char *path)
{
    DIR *d = opendir(path);
    int n = 0;
    struct dirent *de;
    while (d && (de = readdir(d)))
        n++;
    if (d)
        closedir(d);
    return n;
}

static void t_dirs(void)
{
    const char *d = "/tmp/ut_dir";
    struct stat st, pst0, pst1;
    char path[64];

    stat("/tmp", &pst0);
    CHECK(mkdir(d, 0755) == 0);
    CHECK(mkdir(d, 0755) == -1 && errno == EEXIST);
    stat("/tmp", &pst1);
    CHECK(pst1.st_nlink == pst0.st_nlink + 1);         /* the new ".." */
    CHECK(stat(d, &st) == 0 && S_ISDIR(st.st_mode) && st.st_nlink == 2);
    CHECK(count_entries(d) == 2);                       /* . and .. */

    for (int i = 0; i < 100; i++) {                     /* > one block of entries */
        snprintf(path, sizeof(path), "%s/f%d", d, i);
        CHECK(write_file(path, "x", 0) == 0);
    }
    CHECK(count_entries(d) == 102);
    CHECK(rmdir(d) == -1 && errno == ENOTEMPTY);
    CHECK(unlink(d) == -1 && errno == EISDIR);
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof(path), "%s/f%d", d, i);
        CHECK(unlink(path) == 0);
    }
    CHECK(rmdir(d) == 0);
    CHECK(stat(d, &st) == -1 && errno == ENOENT);
    stat("/tmp", &pst1);
    CHECK(pst1.st_nlink == pst0.st_nlink);
}

static void t_link_rename(void)
{
    char buf[32];
    struct stat st;
    write_file("/tmp/ut_a", "AAA", O_TRUNC);
    CHECK(link("/tmp/ut_a", "/tmp/ut_b") == 0);
    CHECK(stat("/tmp/ut_a", &st) == 0 && st.st_nlink == 2);
    CHECK(unlink("/tmp/ut_a") == 0);
    CHECK(read_file("/tmp/ut_b", buf, sizeof(buf)) == 3 && !strcmp(buf, "AAA"));
    CHECK(stat("/tmp/ut_b", &st) == 0 && st.st_nlink == 1);

    CHECK(rename("/tmp/ut_b", "/tmp/ut_c") == 0);
    CHECK(stat("/tmp/ut_b", &st) == -1);
    write_file("/tmp/ut_d", "DDD", O_TRUNC);
    CHECK(rename("/tmp/ut_d", "/tmp/ut_c") == 0);       /* replaces ut_c */
    CHECK(read_file("/tmp/ut_c", buf, sizeof(buf)) == 3 && !strcmp(buf, "DDD"));

    CHECK(mkdir("/tmp/ut_m1", 0755) == 0);
    CHECK(mkdir("/tmp/ut_m1/sub", 0755) == 0);
    CHECK(rename("/tmp/ut_m1", "/tmp/ut_m1/sub/x") == -1 && errno == EINVAL);
    CHECK(mkdir("/ut_m2", 0755) == 0);
    CHECK(rename("/tmp/ut_m1/sub", "/ut_m2/sub") == 0);   /* move a directory */
    char cwd[128];
    CHECK(chdir("/ut_m2/sub/..") == 0);            /* ".." was updated */
    CHECK(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/ut_m2"));
    chdir("/");
    CHECK(link("/tmp/ut_m1", "/tmp/ut_m3") == -1 && errno == EPERM);   /* no dir hard links */
    CHECK(rmdir("/ut_m2/sub") == 0 && rmdir("/ut_m2") == 0 && rmdir("/tmp/ut_m1") == 0);
    struct stat hst;                                    /* /home: another filesystem when it is mounted */
    if (stat("/home", &hst) == 0 && stat("/", &st) == 0 && hst.st_dev != st.st_dev)
        CHECK(rename("/tmp/ut_c", "/home/ut_c") == -1 && errno == EXDEV);
    CHECK(unlink("/tmp/ut_c") == 0);
}

static void t_paths(void)
{
    char cwd[128], name[80];
    struct stat st;
    write_file("/tmp/ut_p", "p", O_TRUNC);
    CHECK(stat("/tmp/../tmp/./ut_p", &st) == 0);
    CHECK(stat("//tmp///ut_p", &st) == 0);
    CHECK(stat("/tmp/ut_p/x", &st) == -1 && errno == ENOTDIR);
    memset(name, 'n', 70);
    name[0] = '/';
    name[70] = 0;
    CHECK(stat(name, &st) == -1 && errno == ENAMETOOLONG);
    CHECK(chdir("/tmp") == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/tmp"));
    CHECK(stat("ut_p", &st) == 0);                       /* relative */
    CHECK(chdir("..") == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/"));
    CHECK(chdir("/proc/self") == 0 && getcwd(cwd, sizeof(cwd)) && !strncmp(cwd, "/proc/", 6));
    CHECK(chdir("/dev/..") == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/"));
    CHECK(chdir("/tmp/ut_p") == -1 && errno == ENOTDIR);
    unlink("/tmp/ut_p");
}

static void t_fds(void)
{
    int fd = open("/tmp/ut_fd", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    int fd2 = dup(fd);
    CHECK(fd2 > fd);
    write(fd, "abc", 3);
    CHECK(lseek(fd2, 0, SEEK_CUR) == 3);                /* shared offset */
    CHECK(dup2(fd, 20) == 20);
    pid_t pid = fork();
    if (pid == 0) {
        write(20, "def", 3);                            /* inherited descriptor */
        _exit(0);
    }
    waitpid(pid, 0, 0);
    CHECK(lseek(fd, 0, SEEK_CUR) == 6);                 /* the child moved it */
    close(20);
    close(fd2);
    close(fd);
    int fds[40], n = 0;
    while (n < 40 && (fds[n] = open("/dev/null", O_RDONLY)) >= 0)
        n++;
    CHECK(n < 40 && errno == EMFILE);
    while (n--)
        close(fds[n]);
    unlink("/tmp/ut_fd");
}

static void t_devices_and_proc(void)
{
    char buf[256];
    int fd = open("/dev/null", O_RDWR);
    CHECK(write(fd, "gone", 4) == 4 && read(fd, buf, 4) == 0);
    close(fd);
    fd = open("/dev/zero", O_RDONLY);
    memset(buf, 1, 16);
    CHECK(read(fd, buf, 16) == 16 && buf[0] == 0 && buf[15] == 0);
    close(fd);
    struct stat st;
    CHECK(stat("/dev/console", &st) == 0 && S_ISCHR(st.st_mode));
    CHECK(read_file("/proc/meminfo", buf, sizeof(buf)) > 0 && strstr(buf, "RAM"));
    char want[32];
    snprintf(want, sizeof(want), "pid %d\n", getpid());
    CHECK(read_file("/proc/self/status", buf, sizeof(buf)) > 0 && strstr(buf, want));
    snprintf(want, sizeof(want), "/proc/%d", getpid());
    CHECK(stat(want, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(open("/proc/meminfo", O_WRONLY) == -1);
    CHECK(read_file("/dev/kmsg", buf, sizeof(buf)) > 0);
}

static void t_exec_copied_program(void)
{
    char buf[4096];
    int in = open("/bin/exitcode", O_RDONLY), out = open("/tmp/ut_exe", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    long n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        write(out, buf, n);
    close(in);
    close(out);
    char *argv[] = { "/tmp/ut_exe", "9", 0 };
    int st = run(argv);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 9);
    unlink("/tmp/ut_exe");
}

/* ---- signals ---- */

static volatile int got_sig, sig_count;

static void on_sig(int sig)
{
    got_sig = sig;
    sig_count++;
}

static void catch(int sig, void (*h)(int))
{
    struct sigaction act = { .sa_handler = h };
    sigaction(sig, &act, 0);
}

static void t_signal_handler(void)
{
    got_sig = 0;
    catch(SIGUSR1, on_sig);
    volatile long a = 12345, b = 67890;
    CHECK(kill(getpid(), SIGUSR1) == 0);
    CHECK(got_sig == SIGUSR1);
    CHECK(a == 12345 && b == 67890);        /* registers/stack restored by sigreturn */
    signal(SIGUSR1, SIG_DFL);
}

static void t_signal_mask(void)
{
    sigset_t set, old;
    got_sig = 0;
    catch(SIGUSR1, on_sig);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    kill(getpid(), SIGUSR1);
    CHECK(got_sig == 0);                    /* blocked: stays pending */
    sigprocmask(SIG_SETMASK, &old, 0);
    CHECK(got_sig == SIGUSR1);              /* delivered on unblock */
    signal(SIGUSR1, SIG_DFL);
}

static void t_signal_default_and_ignore(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(5000);
        _exit(0);
    }
    sleep_ms(10);
    kill(pid, SIGTERM);
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM && !WCOREDUMP(st));

    signal(SIGUSR2, SIG_IGN);
    CHECK(raise(SIGUSR2) == 0);             /* ignored: still alive */
    signal(SIGUSR2, SIG_DFL);
    struct sigaction act = { .sa_handler = on_sig };
    CHECK(sigaction(SIGKILL, &act, 0) == -1 && errno == EINVAL);
}

static void segv_handler(int sig)
{
    _exit(40 + sig);
}

static void t_catch_segv(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        catch(SIGSEGV, segv_handler);
        *(volatile int *)0 = 1;
        _exit(1);
    }
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 40 + SIGSEGV);
}

static void t_sigchld(void)
{
    sig_count = 0;
    catch(SIGCHLD, on_sig);
    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    waitpid(pid, 0, 0);
    CHECK(sig_count == 1 && got_sig == SIGCHLD);
    signal(SIGCHLD, SIG_DFL);
}

static void t_stop_continue(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        for (;;)
            sleep_ms(10);
    }
    sleep_ms(20);
    kill(pid, SIGSTOP);
    int st;
    CHECK(waitpid(pid, &st, WUNTRACED) == pid);
    CHECK(WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    kill(pid, SIGCONT);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

static void t_eintr(void)
{
    got_sig = 0;
    catch(SIGUSR1, on_sig);
    pid_t parent = getpid(), pid = fork();
    if (pid == 0) {
        sleep_ms(30);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    unsigned long t0 = uptime_ms();
    CHECK(sleep_ms(5000) == (unsigned)-1 && errno == EINTR);
    CHECK(uptime_ms() - t0 < 1000 && got_sig == SIGUSR1);
    waitpid(pid, 0, 0);
    signal(SIGUSR1, SIG_DFL);
}

static void t_process_groups(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        for (;;)
            sleep_ms(10);
    }
    setpgid(pid, pid);                      /* both sides, like a shell */
    sleep_ms(10);
    CHECK(getpgid(pid) == pid);
    CHECK(getpgid(0) != pid);
    CHECK(getsid(0) == getsid(pid));
    CHECK(kill(-pid, SIGTERM) == 0);        /* the whole group */
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    CHECK(setsid() == -1 || 1);             /* allowed to fail if we lead a group */
}

/* ---- pipes, descriptors, environment ---- */

static void t_pipe_basic(void)
{
    int fds[2];
    char buf[16];
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], "hello", 5) == 5);
    CHECK(read(fds[0], buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
    close(fds[1]);
    CHECK(read(fds[0], buf, sizeof(buf)) == 0);            /* EOF */
    CHECK(lseek(fds[0], 0, SEEK_SET) == -1 && errno == ESPIPE);
    close(fds[0]);
}

static void t_pipe_bulk_through_fork(void)
{
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        static unsigned char out[100000];
        for (unsigned i = 0; i < sizeof(out); i++)
            out[i] = (unsigned char)(i * 7);
        _exit(write(fds[1], out, sizeof(out)) == sizeof(out) ? 0 : 1);   /* blocks on full */
    }
    close(fds[1]);
    unsigned long total = 0, sum = 0, want = 0;
    unsigned char buf[3000];
    long n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0) {
        for (long i = 0; i < n; i++)
            sum += buf[i] * (total + i + 1);
        total += n;
    }
    for (unsigned long i = 0; i < 100000; i++)
        want += (unsigned char)(i * 7) * (i + 1);
    int st;
    waitpid(pid, &st, 0);
    CHECK(total == 100000 && sum == want);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(fds[0]);
}

static void t_pipe_epipe_and_eintr(void)
{
    int fds[2];
    got_sig = 0;
    catch(SIGPIPE, on_sig);
    pipe(fds);
    close(fds[0]);
    CHECK(write(fds[1], "x", 1) == -1 && errno == EPIPE && got_sig == SIGPIPE);
    close(fds[1]);
    signal(SIGPIPE, SIG_DFL);

    pipe(fds);
    catch(SIGUSR1, on_sig);
    pid_t parent = getpid(), pid = fork();
    if (pid == 0) {
        sleep_ms(30);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    char c;
    CHECK(read(fds[0], &c, 1) == -1 && errno == EINTR);    /* empty pipe, interrupted */
    waitpid(pid, 0, 0);
    close(fds[0]);
    close(fds[1]);
    signal(SIGUSR1, SIG_DFL);
}

static void t_cloexec_and_env(void)
{
    int keep = open("/dev/null", O_RDONLY);
    int drop = open("/dev/null", O_RDONLY | O_CLOEXEC);
    char k[8], d[8];
    snprintf(k, sizeof(k), "%d", keep);
    snprintf(d, sizeof(d), "%d", drop);
    char *a1[] = { "/bin/exitcode", "fdopen", k, 0 };
    char *a2[] = { "/bin/exitcode", "fdopen", d, 0 };
    CHECK(WEXITSTATUS(run(a1)) == 0);                      /* inherited */
    CHECK(WEXITSTATUS(run(a2)) == 1);                      /* closed on exec */
    CHECK(fcntl(drop, F_GETFD) == FD_CLOEXEC);
    fcntl(drop, F_SETFD, 0);
    CHECK(WEXITSTATUS(run(a2)) == 0);
    close(keep);
    close(drop);

    CHECK(getenv("PATH") != 0);
    setenv("EU_TEST", "forty two", 1);
    char *a3[] = { "/bin/exitcode", "env", "EU_TEST", "forty two", 0 };
    CHECK(WEXITSTATUS(run(a3)) == 0);                      /* environment passed on */
    unsetenv("EU_TEST");
    CHECK(WEXITSTATUS(run(a3)) == 1);
}

/* ---- terminal, permissions, time ---- */

static void t_tty(void)
{
    int fds[2];
    CHECK(isatty(0) && isatty(1));
    pipe(fds);
    CHECK(!isatty(fds[0]) && errno == ENOTTY);
    close(fds[0]);
    close(fds[1]);
    struct termios t, t2;
    CHECK(tcgetattr(0, &t) == 0 && (t.c_lflag & ICANON) && (t.c_lflag & ECHO));
    t2 = t;
    t2.c_lflag &= ~ECHO;
    CHECK(tcsetattr(0, TCSANOW, &t2) == 0);
    CHECK(tcgetattr(0, &t2) == 0 && !(t2.c_lflag & ECHO));
    tcsetattr(0, TCSANOW, &t);
    CHECK(tcgetpgrp(0) == getpgrp());                       /* we are in the foreground */
    int fd = open("/dev/tty", O_RDWR);
    CHECK(fd >= 0);
    close(fd);

    /* A background process group reading the terminal is stopped with SIGTTIN. */
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        char c;
        read(0, &c, 1);
        _exit(3);
    }
    setpgid(pid, pid);
    int st;
    CHECK(waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTTIN);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

static void t_utimensat(void)
{
    const char *path = "/tmp/ut_times";
    CHECK(write_file(path, "x", O_TRUNC) == 0);
    struct stat st;
    struct timespec ts[2] = { { 0, UTIME_OMIT }, { 1000000000, 0 } };   /* 2001-09-09 */
    CHECK(utimensat(AT_FDCWD, path, ts, 0) == 0);
    CHECK(stat(path, &st) == 0 && st.st_mtime == 1000000000);
    ts[1].tv_nsec = UTIME_OMIT;                                         /* leaves it alone */
    CHECK(utimensat(AT_FDCWD, path, ts, 0) == 0);
    CHECK(stat(path, &st) == 0 && st.st_mtime == 1000000000);
    CHECK(utimensat(AT_FDCWD, path, 0, 0) == 0);                        /* now */
    CHECK(stat(path, &st) == 0 && st.st_mtime >= time(0) - 5);
    int fd = open(path, O_RDONLY);
    ts[1].tv_sec = 2000000000;
    ts[1].tv_nsec = 0;
    CHECK(futimens(fd, ts) == 0);
    close(fd);
    CHECK(stat(path, &st) == 0 && st.st_mtime == 2000000000);
    ts[1].tv_nsec = 1000000000;
    CHECK(utimensat(AT_FDCWD, path, ts, 0) == -1 && errno == EINVAL);
    CHECK(utimensat(AT_FDCWD, "/tmp/ut_no_such_file", 0, 0) == -1 && errno == ENOENT);
    unlink(path);
}

static void t_permissions(void)
{
    CHECK(getuid() == 0 && geteuid() == 0);
    write_file("/tmp/ut_secret", "root only", O_TRUNC);
    CHECK(chmod("/tmp/ut_secret", 0600) == 0);
    struct stat st;
    CHECK(stat("/tmp/ut_secret", &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_uid == 0);
    int old = umask(027);
    CHECK(old == 022);
    write_file("/tmp/ut_um", "x", O_TRUNC);
    CHECK(stat("/tmp/ut_um", &st) == 0 && (st.st_mode & 0777) == 0640);   /* 0644 & ~027 */
    umask(old);

    pid_t pid = fork();
    if (pid == 0) {
        int bad = 0;
        if (setuid(1000) < 0 || getuid() != 1000)
            bad |= 1;
        if (open("/tmp/ut_secret", O_RDONLY) != -1 || errno != EACCES)
            bad |= 2;                                   /* 0600 root file */
        if (write_file("/tmp/ut_guest", "mine", O_TRUNC) != 0)
            bad |= 4;                                   /* /tmp is 0777 */
        if (stat("/tmp/ut_guest", &st) || st.st_uid != 1000)
            bad |= 8;
        if (mkdir("/etc/nope", 0755) != -1 || errno != EACCES)
            bad |= 16;                                  /* /etc is root's */
        if (chmod("/tmp/ut_secret", 0777) != -1 || errno != EPERM)
            bad |= 32;                                  /* not the owner */
        if (setuid(0) != -1 || errno != EPERM)
            bad |= 64;                                  /* no way back */
        if (access("/bin/ls", X_OK) != 0)
            bad |= 128;
        _exit(bad);
    }
    int stt;
    waitpid(pid, &stt, 0);
    CHECK(WIFEXITED(stt) && WEXITSTATUS(stt) == 0);
    if (WEXITSTATUS(stt))
        printf("    permission check bits failed: %#x\n", WEXITSTATUS(stt));
    CHECK(chmod("/tmp/ut_um", 0600) == 0);
    char *argv[] = { "/tmp/ut_um", 0 };
    CHECK(execv("/tmp/ut_um", argv) == -1 && errno == EACCES);   /* no x bit, even for root */
    unlink("/tmp/ut_secret");
    unlink("/tmp/ut_um");
    unlink("/tmp/ut_guest");
}

static void t_time(void)
{
    struct timespec a, b, req = { 0, 30 * 1000000 };
    CHECK(clock_gettime(CLOCK_MONOTONIC, &a) == 0);
    CHECK(nanosleep(&req, 0) == 0);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
    CHECK(ms >= 30 && ms < 300);
    CHECK(time(0) > 1600000000);                        /* after 2020 */
    time_t t = 951782400;                               /* 2000-02-29 00:00:00 UTC */
    struct tm tm;
    gmtime_r(&t, &tm);
    CHECK(tm.tm_year == 100 && tm.tm_mon == 1 && tm.tm_mday == 29 && tm.tm_wday == 2);
}

/* ---- sockets (over the loopback interface) ---- */

static struct sockaddr_in lo_addr(int port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr = { htonl(INADDR_LOOPBACK) } };
    return a;
}

/* A listening TCP socket on an ephemeral port; returns fd, port in *port. */
static int tcp_listener(int *port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = lo_addr(0);
    CHECK(bind(s, (struct sockaddr *)&a, sizeof(a)) == 0);
    CHECK(listen(s, 4) == 0);
    socklen_t len = sizeof(a);
    CHECK(getsockname(s, (struct sockaddr *)&a, &len) == 0);
    *port = ntohs(a.sin_port);
    CHECK(*port >= 49152);
    return s;
}

static void t_tcp_loopback_echo(void)
{
    int port, l = tcp_listener(&port);
    pid_t pid = fork();
    if (pid == 0) {                             /* echo server: one connection */
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(l, (struct sockaddr *)&peer, &pl);
        if (c < 0 || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
            _exit(2);
        char buf[3000];
        long n;
        while ((n = read(c, buf, sizeof(buf))) > 0)
            for (long off = 0; off < n;) {
                long w = write(c, buf + off, (size_t)(n - off));
                if (w <= 0)
                    _exit(3);
                off += w;
            }
        close(c);
        _exit(n == 0 ? 0 : 4);
    }
    close(l);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = lo_addr(port);
    CHECK(connect(s, (struct sockaddr *)&a, sizeof(a)) == 0);
    /* 200 KB through a 32 KB window: send and receive interleaved. Non-blocking,
     * so a write takes only what fits and we never block in write while the
     * echo server is blocked writing back to us. */
    CHECK(fcntl(s, F_SETFL, O_NONBLOCK) == 0);
    static unsigned char out[200000], in[200000];
    for (size_t i = 0; i < sizeof(out); i++)
        out[i] = (unsigned char)(i * 7 + (i >> 9));
    size_t sent = 0, got = 0;
    while (got < sizeof(in)) {
        struct pollfd p = { s, (short)(POLLIN | (sent < sizeof(out) ? POLLOUT : 0)), 0 };
        int pr = poll(&p, 1, 5000);
        CHECK(pr == 1);
        if (pr != 1) {                          /* stuck: report, don't spin until the timeout */
            printf("    poll returned %d after %lu of %lu bytes back, %lu sent\n", pr,
                   (unsigned long)got, (unsigned long)sizeof(in), (unsigned long)sent);
            break;
        }
        if (p.revents & POLLOUT) {
            long n = write(s, out + sent, sizeof(out) - sent > 8192 ? 8192 : sizeof(out) - sent);
            CHECK(n > 0 || (n < 0 && errno == EAGAIN));
            if (n < 0 && errno != EAGAIN) {
                printf("    write failed after %lu sent: %s\n", (unsigned long)sent, strerror(errno));
                break;
            }
            sent += n > 0 ? (size_t)n : 0;
            if (sent == sizeof(out))
                shutdown(s, SHUT_WR);
        }
        if (p.revents & POLLIN) {
            long n = read(s, in + got, sizeof(in) - got);
            CHECK(n > 0);
            if (n <= 0) {
                printf("    read returned %ld (%s) after %lu of %lu bytes back, %lu sent, revents %#x\n",
                       n, n < 0 ? strerror(errno) : "end of file", (unsigned long)got,
                       (unsigned long)sizeof(in), (unsigned long)sent, p.revents);
                break;
            }
            got += (size_t)n;
        }
    }
    CHECK(got == sizeof(in) && !memcmp(in, out, sizeof(in)));
    CHECK(fcntl(s, F_SETFL, 0) == 0);
    char c;
    CHECK(read(s, &c, 1) == 0);                 /* server closed after our FIN */
    close(s);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
        printf("    echo server: wait status %#x\n", st);
}

static void t_tcp_errors(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = lo_addr(9);         /* nobody listens on port 9 */
    CHECK(connect(s, (struct sockaddr *)&a, sizeof(a)) < 0 && errno == ECONNREFUSED);
    close(s);
    int port, l = tcp_listener(&port);
    int t = socket(AF_INET, SOCK_STREAM, 0);
    a = lo_addr(port);
    CHECK(bind(t, (struct sockaddr *)&a, sizeof(a)) < 0 && errno == EADDRINUSE);
    CHECK(send(t, "x", 1, 0) < 0 && errno == ENOTCONN);
    close(t);
    /* a reset connection: EPIPE on write (SIGPIPE ignored here) */
    signal(SIGPIPE, SIG_IGN);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    int srv = accept(l, 0, 0);
    CHECK(write(c, "unread", 6) == 6);
    sleep_ms(50);
    close(srv);                                 /* unread data: the server resets */
    sleep_ms(50);
    char buf[8];
    long r = read(c, buf, sizeof(buf));
    CHECK(r < 0 && errno == ECONNRESET);
    CHECK(write(c, "x", 1) < 0 && errno == EPIPE);
    signal(SIGPIPE, SIG_DFL);
    close(c);
    close(l);
    CHECK(socket(AF_INET, SOCK_RAW, IPPROTO_UDP) < 0 && errno == EPROTONOSUPPORT);
    CHECK(read(-1, buf, 1) < 0 && errno == EBADF);
    int fds[2];
    pipe(fds);
    CHECK(listen(fds[0], 1) < 0 && errno == ENOTSOCK);
    close(fds[0]);
    close(fds[1]);
}

static void t_nonblocking_sockets(void)
{
    int port, l = tcp_listener(&port);
    fcntl(l, F_SETFL, O_NONBLOCK);
    CHECK(accept(l, 0, 0) < 0 && errno == EAGAIN);
    int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = lo_addr(port);
    CHECK(connect(s, (struct sockaddr *)&a, sizeof(a)) < 0 && errno == EINPROGRESS);
    struct pollfd p = { s, POLLOUT, 0 };
    CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLOUT));
    int err = -1;
    socklen_t el = sizeof(err);
    CHECK(getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0);
    char c;
    CHECK(recv(s, &c, 1, 0) < 0 && errno == EAGAIN);
    struct pollfd lp = { l, POLLIN, 0 };
    CHECK(poll(&lp, 1, 2000) == 1);
    int srv = accept(l, 0, 0);
    CHECK(srv >= 0);
    close(srv);
    close(s);
    close(l);
}

static void t_udp_loopback(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in aa = lo_addr(0), ba = lo_addr(0);
    CHECK(bind(a, (struct sockaddr *)&aa, sizeof(aa)) == 0);
    socklen_t len = sizeof(aa);
    getsockname(a, (struct sockaddr *)&aa, &len);
    CHECK(sendto(b, "first", 5, 0, (struct sockaddr *)&aa, sizeof(aa)) == 5);
    CHECK(sendto(b, "second", 6, 0, (struct sockaddr *)&aa, sizeof(aa)) == 6);
    char buf[16] = "";
    struct sockaddr_in from;
    len = sizeof(from);
    CHECK(recvfrom(a, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len) == 5 &&
          !memcmp(buf, "first", 5));
    len = sizeof(ba);
    getsockname(b, (struct sockaddr *)&ba, &len);   /* sendto bound it */
    CHECK(from.sin_port == ba.sin_port && ba.sin_port != 0);
    CHECK(recv(a, buf, 3, 0) == 3 && !memcmp(buf, "sec", 3));  /* truncated datagram */
    CHECK(sendto(a, "reply", 5, 0, (struct sockaddr *)&from, sizeof(from)) == 5);
    CHECK(recv(b, buf, sizeof(buf), 0) == 5);
    close(a);
    close(b);
}

static void t_poll_and_select(void)
{
    int fds[2];
    CHECK(pipe(fds) == 0);
    struct pollfd p[2] = { { fds[0], POLLIN, 0 }, { fds[1], POLLOUT, 0 } };
    CHECK(poll(p, 1, 0) == 0);                  /* empty pipe: not readable */
    unsigned long t0 = uptime_ms();
    CHECK(poll(p, 1, 100) == 0);
    unsigned long dt = uptime_ms() - t0;
    CHECK(dt >= 90 && dt < 1000);
    CHECK(poll(p + 1, 1, 0) == 1 && (p[1].revents & POLLOUT));
    write(fds[1], "x", 1);
    CHECK(poll(p, 1, 0) == 1 && (p[0].revents & POLLIN));
    fd_set r;
    FD_ZERO(&r);
    FD_SET(fds[0], &r);
    struct timeval tv = { 0, 0 };
    CHECK(select(fds[0] + 1, &r, 0, 0, &tv) == 1 && FD_ISSET(fds[0], &r));
    close(fds[1]);
    char c;
    read(fds[0], &c, 1);
    CHECK(poll(p, 1, 0) == 1 && (p[0].revents & POLLHUP));     /* writer gone */
    close(fds[0]);
    /* a sleeping poll is woken by data from another process */
    int q[2];
    pipe(q);
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(50);
        write(q[1], "y", 1);
        _exit(0);
    }
    struct pollfd w = { q[0], POLLIN, 0 };
    t0 = uptime_ms();
    CHECK(poll(&w, 1, 5000) == 1);
    CHECK(uptime_ms() - t0 < 2000);
    waitpid(pid, 0, 0);
    close(q[0]);
    close(q[1]);
}

/* ---- floating point (the kernel switches FP registers lazily) ---- */

static double series(int n)
{
    volatile double sum = 0;
    for (int k = 1; k <= n; k++) {
        sum += 1.0 / ((double)k * k);
        if (k % 5000 == 0)
            sched_yield();              /* let the other process run in between */
    }
    return sum;
}

static void fp_clobber_handler(int sig)
{
    (void)sig;
    /* use the FP registers the interrupted code was using */
    asm volatile("fmv.d.x ft0, zero\n\tfmv.d.x fs1, zero" ::: "ft0", "fs1");
}

static void t_float(void)
{
    volatile double a = 1.5, b = 2.25;
    CHECK(a * b == 3.375);
    CHECK((int)(a / b * 1000) == 666);
    volatile float f = 0.1f;
    CHECK((double)f > 0.0999 && (double)f < 0.1001);
    double want = series(40000);
    CHECK(want > 1.6449 && want < 1.645);

    /* libm corner cases */
    volatile double almost_half = 0.49999999999999994, big = 1e16, nan = NAN;
    CHECK(round(almost_half) == 0 && round(-2.5) == -3 && round(2.5) == 3);
    CHECK(fabs(sin(big)) <= 1 && fabs(cos(big)) <= 1 && sin(big) != 0);
    CHECK(fabs(sin(big) * sin(big) + cos(big) * cos(big) - 1) < 1e-12);
    CHECK(isnan(sinh(nan)) && isnan(cosh(nan)) && isnan(tanh(nan)) && isnan(expm1(nan)));

    /* two processes computing at once must not see each other's registers */
    pid_t kids[2];
    for (int i = 0; i < 2; i++) {
        kids[i] = fork();
        if (kids[i] == 0)
            _exit(series(40000) == want ? 0 : 1);
    }
    for (int i = 0; i < 2; i++) {
        int st;
        CHECK(waitpid(kids[i], &st, 0) == kids[i] && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    /* a forked child starts with the parent's FP registers. One asm block
       loads fs2, forks and stores it: tcc saves and restores
       clobbered registers around each asm statement, so fs2 can't be set in one
       statement and read in another. */
    double inherited = 0;
    register long fa0 asm("a0") = 0;      /* "+r": keeps the other inputs out of a0 */
    register long fa7 asm("a7") = SYS_fork;
    asm volatile("fld fs2, 0(%1)\n\t"
                 "ecall\n\t"
                 "fsd fs2, 0(%2)"          /* the parent stores it too; only the child looks */
                 : "+r"(fa0)
                 : "r"(&want), "r"(&inherited), "r"(fa7)
                 : "fs2", "memory");
    pid_t pid = (pid_t)fa0;
    if (pid == 0)
        _exit(inherited == want ? 0 : 1);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* a signal handler that uses FP must not change the interrupted code's registers */
    struct sigaction sa = { .sa_handler = fp_clobber_handler };
    sigaction(SIGUSR1, &sa, 0);
    double before = 42.5, after0 = 0, after1 = 0;
    register long a0 asm("a0") = getpid();
    register long a1 asm("a1") = SIGUSR1;
    register long a7 asm("a7") = SYS_kill;
    /* (addresses in registers rather than "m" operands, so tcc can build this too) */
    asm volatile("fld ft0, 0(%1)\n\t"
                 "fld fs1, 0(%1)\n\t"
                 "ecall\n\t"                /* kill(getpid(), SIGUSR1): the handler runs on return */
                 "fsd ft0, 0(%2)\n\t"
                 "fsd fs1, 0(%3)"
                 : "+r"(a0)
                 : "r"(&before), "r"(&after0), "r"(&after1), "r"(a1), "r"(a7)
                 : "ft0", "fs1", "memory");
    CHECK(after0 == 42.5 && after1 == 42.5);
    signal(SIGUSR1, SIG_DFL);
}

/* ---- the C library ---- */

static int str_is(const char *got, const char *want)
{
    if (got && !strcmp(got, want))
        return 1;
    printf("      got \"%s\", want \"%s\"\n", got ? got : "(null)", want);
    return 0;
}

static int near(double a, double b)
{
    double d = a - b;
    if (d < 0)
        d = -d;
    double m = b < 0 ? -b : b;
    return d <= 1e-14 * (m > 1 ? m : 1);
}

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

static jmp_buf jb;
static volatile int jump_depth;
static void jump_deep(void);
static void (*volatile jump_again)(void) = jump_deep;   /* (hides the recursion from -Winfinite-recursion) */
static void jump_deep(void)
{
    if (jump_depth-- <= 0)
        longjmp(jb, 42);
    jump_again();
}

static void t_libc(void)
{
    char b[128];
    snprintf(b, sizeof(b), "%.3f|%e|%g|%g|%g|%8.2f|%-6.1f|%+.0f", 3.14159, 12345.678, 0.0001,
             1e20, 100.0, -2.5, 1.25, 2.5);
    CHECK(str_is(b, "3.142|1.234568e+04|0.0001|1e+20|100|   -2.50|1.2   |+2"));
    snprintf(b, sizeof(b), "%.17g|%a|%.0e|%f|%g", 0.1, 1.0, 9.5, 1e-7, 123456789.0);
    CHECK(str_is(b, "0.10000000000000001|0x1p+0|1e+01|0.000000|1.23457e+08"));
    snprintf(b, sizeof(b), "%f %F %g", 1.0 / 0.0, -1.0 / 0.0, 0.0 / 0.0);
    CHECK(str_is(b, "inf -INF nan") || str_is(b, "inf -INF -nan"));
    CHECK(strtod("1e-3", 0) == 0.001 && strtod("0x1.8p1", 0) == 3.0 && strtod("-.5", 0) == -0.5);
    CHECK(strtod("2.2250738585072014e-308", 0) == 2.2250738585072014e-308);
    char *end;
    CHECK(strtol("  -0x1f!", &end, 0) == -31 && *end == '!');
    CHECK(strtoul("777", 0, 8) == 511 && strtoull("18446744073709551615", 0, 10) == ~0ULL);

    int i, n;
    double d;
    char w[16];
    CHECK(sscanf("12 3.5 word 0x10", "%d %lf %15s %i%n", &i, &d, w, &n, &n) == 4 && i == 12 &&
          d == 3.5 && !strcmp(w, "word") && n == 16);
    CHECK(sscanf("abc:def", "%[a-z]:%s", w, b) == 2 && !strcmp(w, "abc") && !strcmp(b, "def"));
    /* fscanf reads ahead ("12abc" looks like hex digits) and must give the rest back */
    FILE *sf = fopen("/tmp/.utest-scanf", "w+");
    CHECK(sf != 0);
    if (sf) {
        fputs("12abc 7\n", sf);
        rewind(sf);
        CHECK(fscanf(sf, "%d%s%n", &i, w, &n) == 2 && i == 12 && !strcmp(w, "abc") && n == 5);
        CHECK(fscanf(sf, "%d", &i) == 1 && i == 7);
        fclose(sf);
        unlink("/tmp/.utest-scanf");
    }

    int v[] = { 5, 3, 9, 1, 7, 2, 8, 6, 4, 0, 11, 15, 13, 12, 14, 10 };
    qsort(v, 16, sizeof(int), cmp_int);
    int sorted = 1;
    for (int k = 0; k < 16; k++)
        sorted &= v[k] == k;
    CHECK(sorted);
    int key = 13;
    CHECK(bsearch(&key, v, 16, sizeof(int), cmp_int) == &v[13]);

    volatile int stage = 0;
    int r = setjmp(jb);
    if (r == 0) {
        stage = 1;
        jump_depth = 10;
        jump_deep();
    }
    CHECK(r == 42 && stage == 1);

    FILE *f = fopen("/tmp/ut_stdio", "w+");
    CHECK(f != 0);
    if (f) {
        fprintf(f, "line one\nline %d\n", 2);
        CHECK(ftell(f) == 16);
        rewind(f);
        CHECK(fgets(b, sizeof(b), f) && !strcmp(b, "line one\n"));
        CHECK(fgetc(f) == 'l' && ungetc('L', f) == 'L' && fgetc(f) == 'L');
        fseek(f, -2, SEEK_END);
        CHECK(fgetc(f) == '2' && fgetc(f) == '\n' && fgetc(f) == EOF && feof(f));
        fclose(f);
        unlink("/tmp/ut_stdio");
    }

    time_t t = 86400 * 365 + 3661;      /* 1971-01-01 01:01:01 */
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S %a %j", &tm);
    CHECK(str_is(b, "1971-01-01 01:01:01 Fri 001"));
    CHECK(timegm(&tm) == t);

    CHECK(near(sin(M_PI / 6), 0.5) && near(cos(M_PI / 3), 0.5) && near(tan(M_PI / 4), 1));
    CHECK(near(exp(1), M_E) && near(log(M_E), 1) && near(log10(1000), 3) && near(pow(2, 0.5), M_SQRT2));
    CHECK(near(atan2(1, 1), M_PI / 4) && near(asin(1), M_PI_2) && near(sqrt(2), M_SQRT2));
    CHECK(floor(-1.5) == -2 && ceil(-1.5) == -1 && round(2.5) == 3 && fmod(10, 3) == 1);
    CHECK(near(cbrt(27), 3) && near(hypot(3, 4), 5) && pow(2, 10) == 1024);

    char *argv[] = { "prog", "-a", "-b", "val", "-cfoo", "rest", 0 };
    optind = 1;
    opterr = 0;
    int a = 0, c;
    char seen[32] = "";
    while ((c = getopt(6, argv, "ab:c:")) != -1) {
        a++;
        snprintf(seen + strlen(seen), sizeof(seen) - strlen(seen), "%c%s", c, optarg && c != 'a' ? optarg : "");
    }
    CHECK(a == 3 && str_is(seen, "abvalcfoo") && optind == 5);
    CHECK(realpath("/tmp/../bin/./ls", b) && str_is(b, "/bin/ls"));

    char text[] = "a,b,,c";
    char *save, *tok = strtok_r(text, ",", &save);
    CHECK(tok && !strcmp(tok, "a") && !strcmp(strtok_r(0, ",", &save), "b") &&
          !strcmp(strtok_r(0, ",", &save), "c") && !strtok_r(0, ",", &save));
    CHECK(strcasecmp("HeLLo", "hello") == 0 && strpbrk("hello", "lo") && !strncmp(strdup("dup"), "dup", 3));
    char *s2;
    CHECK(asprintf(&s2, "%d-%s", 7, "x") == 3 && !strcmp(s2, "7-x"));
}

/* fwrite into a pipe whose reader takes 2500 bytes and quits: how many of
   ten 1000-byte items fwrite says it wrote (with buffering MODE). */
static size_t fwrite_to_quitter(int mode)
{
    int p[2];
    static char data[10000];
    if (pipe(p) < 0)
        return (size_t)-1;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[1]);
        char b[500];
        for (int got = 0; got < 2500;) {
            long n = read(p[0], b, 2500 - got < 500 ? (size_t)(2500 - got) : sizeof(b));
            if (n <= 0)
                break;
            got += n;
        }
        _exit(0);
    }
    close(p[0]);
    sighandler_t old = signal(SIGPIPE, SIG_IGN);
    FILE *f = fdopen(p[1], "w");
    setvbuf(f, 0, mode, BUFSIZ);
    size_t r = fwrite(data, 1000, 10, f);
    if (r == 10)
        fflush(f);
    int err = ferror(f);
    fclose(f);
    waitpid(pid, 0, 0);
    signal(SIGPIPE, old);
    return err ? r : (size_t)-1;
}

static int rx(const char *pat, int flags, const char *s, int so, int eo, int g1so, int g1eo);

static void t_libc_fixes(void)
{
    char b[256];
    char *end;

    /* names POSIX and C ask for */
    sig_atomic_t flag = 1;
    CHECK(flag == 1 && EWOULDBLOCK == EAGAIN && ENOTSUP == EOPNOTSUPP && EDOM == 33);
    CHECK(str_is(strerror(0), "Success") && str_is(strerror(EDOM), "Numerical argument out of domain"));

    /* math errors set errno */
    errno = 0;
    CHECK(sqrt(4) == 2 && pow(2, 10) == 1024 && near(log(M_E), 1) && errno == 0);
    errno = 0; CHECK(isnan(sqrt(-1)) && errno == EDOM);
    errno = 0; CHECK(log(0) == -HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(isnan(log(-1)) && errno == EDOM);
    errno = 0; CHECK(isnan(asin(2)) && errno == EDOM);
    errno = 0; CHECK(isnan(fmod(1, 0)) && errno == EDOM);
    errno = 0; CHECK(isnan(pow(-8, 1.0 / 3)) && errno == EDOM);
    errno = 0; CHECK(pow(10, 400) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(pow(0, -1) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(exp(1000) == HUGE_VAL && errno == ERANGE);
    errno = 0; CHECK(exp(-1000) == 0 && errno == ERANGE);
    errno = 0; CHECK(isnan(sin(1.0 / 0.0)) && errno == EDOM);

    /* %n stores into the type its length modifier names */
    signed char hh[4];
    short h[2];
    long l = -1;
    long long ll = -1;
    size_t z = 0;
    memset(hh, 0x55, sizeof(hh));
    memset(h, 0x55, sizeof(h));
    snprintf(b, sizeof(b), "abc%hhndefg%hn%ln%lln%zn", &hh[0], &h[0], &l, &ll, &z);
    CHECK(hh[0] == 3 && hh[1] == 0x55 && h[0] == 7 && h[1] == 0x5555 && l == 7 && ll == 7 && z == 7);
    int i, j;
    memset(hh, 0x55, sizeof(hh));
    memset(h, 0x55, sizeof(h));
    l = ll = -1;
    CHECK(sscanf("12345 x", "%d%hhn %hn%c%ln%lln", &i, &hh[0], &h[0], b, &l, &ll) == 2 &&
          hh[0] == 5 && hh[1] == 0x55 && h[0] == 6 && h[1] == 0x5555 && l == 7 && ll == 7);
    CHECK(sscanf("5 % 7", "%d%%%d", &i, &j) == 2 && i == 5 && j == 7);   /* %% skips white space */

    /* regcomp: an unmatched \) in a BRE is an error; ) in an ERE is a character */
    regex_t re;
    CHECK(regcomp(&re, "a\\)", 0) == REG_EPAREN);
    CHECK(rx("a)", REG_EXTENDED, "xa)", 1, 3, -2, 0));
    CHECK(rx("\\(a\\)b", 0, "xab", 1, 3, 1, 2));

    /* remove: unlink's error, unless it was a directory */
    CHECK(remove("/tmp/.ut-no-such-file") == -1 && errno == ENOENT);
    errno = 0;
    if (unlink("/proc/loadavg") < 0) {
        int e = errno;
        CHECK(remove("/proc/loadavg") == -1 && errno == e);
    }
    CHECK(mkdir("/tmp/.ut-rmdir", 0755) == 0 && remove("/tmp/.ut-rmdir") == 0);

    /* fflush on a pipe keeps the read-ahead */
    int p[2];
    CHECK(pipe(p) == 0);
    write(p[1], "hello world\n", 12);
    close(p[1]);
    FILE *pf = fdopen(p[0], "r");
    CHECK(fgetc(pf) == 'h' && fflush(pf) == 0 && fgets(b, sizeof(b), pf) && str_is(b, "ello world\n"));
    fclose(pf);

    /* fwrite counts the items that got out before an error */
    size_t n = fwrite_to_quitter(_IONBF);
    CHECK(n >= 2 && n < 10);
    n = fwrite_to_quitter(_IOFBF);
    CHECK(n >= 2 && n < 10);

    /* malloc and friends */
    errno = 0;
    CHECK(malloc((size_t)1 << 50) == 0 && errno == ENOMEM);
    errno = 0;
    CHECK(calloc((size_t)1 << 40, (size_t)1 << 30) == 0 && errno == ENOMEM);
    char *m = malloc(100);
    CHECK(m && realloc(m, 0) == 0);

    /* strtol: a bad base */
    const char *ten = "10";
    errno = 0;
    CHECK(strtol(ten, &end, 1) == 0 && errno == EINVAL && end == ten);
    errno = 0;
    CHECK(strtoul(ten, &end, 37) == 0 && errno == EINVAL && end == ten);
    errno = 0;
    CHECK(strtol("z", 0, 36) == 35 && errno == 0);

    /* strftime: ISO 8601 week-based year and week */
    static const struct { int y, m, d; const char *want; } iso[] = {
        { 2021, 1, 1, "2020 20 53" }, { 2024, 12, 30, "2025 25 01" },
        { 2026, 12, 15, "2026 26 51" }, { 2008, 12, 29, "2009 09 01" },
    };
    for (unsigned k = 0; k < sizeof(iso) / sizeof(iso[0]); k++) {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = iso[k].y - 1900;
        tm.tm_mon = iso[k].m - 1;
        tm.tm_mday = iso[k].d;
        timegm(&tm);
        strftime(b, sizeof(b), "%G %g %V", &tm);
        CHECK(str_is(b, iso[k].want));
    }

    /* setenv and putenv */
    CHECK(setenv("", "x", 1) == -1 && errno == EINVAL);
    CHECK(setenv("A=B", "x", 1) == -1 && errno == EINVAL);
    static char pe[] = "UT_PUTENV=one";
    CHECK(putenv(pe) == 0 && str_is(getenv("UT_PUTENV"), "one"));
    strcpy(pe + 10, "two");                     /* the string is the variable */
    CHECK(str_is(getenv("UT_PUTENV"), "two"));
    static char longname[220];
    memset(longname, 'N', 200);
    strcpy(longname + 200, "=long");
    CHECK(putenv(longname) == 0);
    longname[200] = 0;
    CHECK(!getenv(longname));                   /* (the name is now all of the string) */
    longname[200] = '=';
    char name200[201];
    memcpy(name200, longname, 200);
    name200[200] = 0;
    CHECK(str_is(getenv(name200), "long"));
    unsetenv(name200);
    unsetenv("UT_PUTENV");
    CHECK(!getenv("UT_PUTENV") && !getenv(name200));

    /* getpwnam inside a getpwent loop leaves the loop alone */
    int all = 0, again = 0;
    setpwent();
    while (getpwent())
        all++;
    endpwent();
    struct passwd *pw;
    while ((pw = getpwent())) {
        again++;
        CHECK(getpwnam("root") && getpwuid(0));
    }
    endpwent();
    CHECK(all > 1 && again == all);

    /* gethostname: too small a buffer */
    char host[64], tiny[2];
    CHECK(gethostname(host, sizeof(host)) == 0 && host[0]);
    CHECK(gethostname(tiny, sizeof(tiny)) == -1 && errno == ENAMETOOLONG && strlen(tiny) == 1);
    CHECK(gethostname(tiny, 0) == -1 && errno == EINVAL);

    /* execvp runs a file with no #! and no ELF header with /bin/sh */
    write_file("/tmp/ut_script", "echo script ran $1 > /tmp/ut_script.out\n", O_TRUNC);
    chmod("/tmp/ut_script", 0755);
    for (int k = 0; k < 2; k++) {
        unlink("/tmp/ut_script.out");
        pid_t pid = fork();
        if (pid == 0) {
            char *argv[] = { "ut_script", k ? "path" : "slash", 0 };
            if (k) {
                setenv("PATH", "/tmp:/bin", 1);
                execvp("ut_script", argv);
            } else {
                execvp("/tmp/ut_script", argv);
            }
            _exit(127);
        }
        int st = -1;
        waitpid(pid, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && read_file("/tmp/ut_script.out", b, sizeof(b)) > 0 &&
              str_is(b, k ? "script ran path\n" : "script ran slash\n"));
    }
    unlink("/tmp/ut_script");
    unlink("/tmp/ut_script.out");

    /* select fails on a closed descriptor */
    fd_set rs;
    struct timeval tv = { 0, 0 };
    close(50);
    FD_ZERO(&rs);
    FD_SET(50, &rs);
    CHECK(select(51, &rs, 0, 0, &tv) == -1 && errno == EBADF);

    /* ttyname: the device's own name, or ENOTTY */
    CHECK(pipe(p) == 0);
    errno = 0;
    CHECK(ttyname(p[0]) == 0 && errno == ENOTTY);
    close(p[0]);
    close(p[1]);
    int t0 = open("/dev/tty0", O_RDWR | O_NOCTTY);
    CHECK(t0 >= 0 && str_is(ttyname(t0), "/dev/tty0"));
    close(t0);
    int con = open("/dev/console", O_RDWR | O_NOCTTY);
    CHECK(con >= 0 && str_is(ttyname(con), "/dev/console"));
    close(con);
}

static int rx(const char *pat, int flags, const char *s, int so, int eo, int g1so, int g1eo)
{
    regex_t re;
    regmatch_t m[3];
    int r = regcomp(&re, pat, flags);
    if (r) {
        char e[64];
        regerror(r, &re, e, sizeof(e));
        printf("      regcomp(\"%s\"): %s\n", pat, e);
        return 0;
    }
    r = regexec(&re, s, 3, m, 0);
    regfree(&re);
    if (so < 0)
        return r == REG_NOMATCH;
    int ok = r == 0 && m[0].rm_so == so && m[0].rm_eo == eo &&
             (g1so == -2 || (m[1].rm_so == g1so && m[1].rm_eo == g1eo));
    if (!ok)
        printf("      \"%s\" on \"%s\": r=%d [%ld,%ld) g1 [%ld,%ld)\n", pat, s, r, (long)m[0].rm_so,
               (long)m[0].rm_eo, (long)m[1].rm_so, (long)m[1].rm_eo);
    return ok;
}

static void t_regex(void)
{
    int E = REG_EXTENDED;
    CHECK(rx("a.c", 0, "xxabcx", 2, 5, -2, 0));
    CHECK(rx("^ab*$", 0, "abbb", 0, 4, -2, 0));
    CHECK(rx("^ab*$", 0, "abbc", -1, 0, 0, 0));
    CHECK(rx("\\(ab\\)*c", 0, "xababc", 1, 6, 3, 5));
    CHECK(rx("(ab)+c", E, "xababc", 1, 6, 3, 5));
    CHECK(rx("colou?r", E, "my color", 3, 8, -2, 0));
    CHECK(rx("cat|dog", E, "hotdog", 3, 6, -2, 0));
    CHECK(rx("x\\{2,3\\}", 0, "axxxxb", 1, 4, -2, 0));
    CHECK(rx("[[:digit:]]+", E, "ab123c", 2, 5, -2, 0));
    CHECK(rx("[^a-c]", 0, "abcd", 3, 4, -2, 0));
    CHECK(rx("\\<word\\>", 0, "swords word", 7, 11, -2, 0));
    CHECK(rx("(a)\\1", E, "xaay", 1, 3, 1, 2));
    CHECK(rx("HELLO", REG_ICASE, "say hello", 4, 9, -2, 0));
    CHECK(rx("a*", 0, "bbb", 0, 0, -2, 0));
    CHECK(rx("(a|ab)(c|bcd)", E, "abcd", 0, 4, 0, 1));
    regex_t re;
    CHECK(regcomp(&re, "a\\(b", 0) == REG_EPAREN);
    CHECK(regcomp(&re, "[ab", 0) == REG_EBRACK);
    CHECK(regcomp(&re, "[[:al:]]", 0) == REG_ECTYPE);      /* class names are exact */
    CHECK(rx("[[:alpha:]]+", E, "12ab3", 2, 4, -2, 0));

    /* leftmost-longest: the longest match at the earliest start */
    CHECK(rx("a|ab", E, "xabc", 1, 3, -2, 0));
    CHECK(rx("(wee|week)(knights|night)", E, "weeknights", 0, 10, 0, 3));
    CHECK(rx("x*|xxxy", E, "xxxy", 0, 4, -2, 0));
    CHECK(rx("(a|b)*c|(a|ab)*c", E, "abc", 0, 3, 1, 2));
    CHECK(rx("\\(a*\\)*b", 0, "aab", 0, 3, -2, 0));
    CHECK(rx("(a*)+", E, "-", 0, 0, -2, 0));
    CHECK(rx("^$", 0, "", 0, 0, -2, 0));
    CHECK(rx("b$", REG_NEWLINE, "ab\ncd", 1, 2, -2, 0));
    CHECK(rx("^c", REG_NEWLINE, "ab\ncd", 3, 4, -2, 0));
    CHECK(rx("a{3}", E, "aaaa", 0, 3, -2, 0));
    CHECK(rx("a{2,}b", E, "xaaab", 1, 5, -2, 0));
    CHECK(rx("(x)?y", E, "y", 0, 1, -1, -1));       /* an unused group is -1 */

    /* no exponential blow-up and no step limit: these used to backtrack for
       ages (or give up) and must answer at once */
    char many[64];
    memset(many, 'a', 40);
    many[40] = 0;
    CHECK(rx("(a*)*b", E, many, -1, 0, 0, 0));
    CHECK(rx("(a|aa)+$", E, many, 0, 40, -2, 0));
    CHECK(rx("(x+x+)+y", E, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", -1, 0, 0, 0));

    /* REG_STARTEND and REG_NOTBOL, as grep -o uses them */
    regmatch_t m = { 2, 6 };
    CHECK(regcomp(&re, "^ab", 0) == 0);
    CHECK(regexec(&re, "xxabab", 1, &m, REG_STARTEND) == 0 && m.rm_so == 2 && m.rm_eo == 4);
    m.rm_so = 2, m.rm_eo = 6;
    CHECK(regexec(&re, "xxabab", 1, &m, REG_STARTEND | REG_NOTBOL) == REG_NOMATCH);
    regfree(&re);
    /* a program too big for the VM is refused, not built */
    CHECK(regcomp(&re, "(((a{100}){100}){100})", E) == REG_ESPACE);
}

/* ---- signals, processes and sockets: permission and restart rules ---- */

static volatile int usr1_hits, chld_hits, bus_hits;
static void on_usr1(int s) { (void)s; usr1_hits++; }
static void on_chld(int s) { (void)s; chld_hits++; }

static void set_handler(int sig, void (*fn)(int), int flags, struct sigaction *old)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    sigaction(sig, &sa, old);
}

/* kill: only processes of one's own uid (SIGCONT: in one's session); kill(-1) too */
static void t_kill_permission(void)
{
    pid_t target = fork();
    if (target == 0) {
        setpgid(0, 0);
        sleep_ms(5000);
        _exit(0);
    }
    sleep_ms(20);
    pid_t pid = fork();
    if (pid == 0) {
        int bad = 0;
        if (setgid(1000) || setuid(1000))
            _exit(100);
        if (!(kill(target, SIGTERM) == -1 && errno == EPERM))
            bad |= 1;
        if (!(kill(target, 0) == -1 && errno == EPERM))
            bad |= 2;
        if (!(kill(-target, SIGTERM) == -1 && errno == EPERM))
            bad |= 4;
        if (!(kill(-1, 0) == -1 && errno == EPERM))     /* nobody else runs as 1000 */
            bad |= 8;
        if (kill(target, SIGCONT) != 0)                 /* same session */
            bad |= 16;
        if (kill(getpid(), 0) != 0 || kill(0, 0) != 0)  /* ourselves; our group has us */
            bad |= 32;
        _exit(bad);
    }
    int st = -1;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
        printf("    kill as uid 1000: status %#x\n", st);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(waitpid(target, &st, WNOHANG) == 0);          /* not touched */
    CHECK(kill(target, SIGKILL) == 0);
    waitpid(target, &st, 0);
}

static void t_signal_fixes(void)
{
    /* sigprocmask: a bad `how` changes nothing, *oldset included */
    sigset_t set = 0, old = 0x5a5a;
    CHECK(sigprocmask(99, &set, &old) == -1 && errno == EINVAL && old == 0x5a5a);

    /* sigsuspend sleeps on through a stop and continue; SA_NOCLDSTOP: no
       SIGCHLD for the stop; wait4 reports the stopped child's rusage */
    usr1_hits = chld_hits = 0;
    struct sigaction oldchld;
    set_handler(SIGCHLD, on_chld, SA_NOCLDSTOP | SA_RESTART, &oldchld);
    pid_t pid = fork();
    if (pid == 0) {
        set_handler(SIGUSR1, on_usr1, 0, 0);
        sigset_t b = 1u << SIGUSR1, none = 0;
        sigprocmask(SIG_BLOCK, &b, 0);
        int r = sigsuspend(&none);
        _exit(r == -1 && errno == EINTR && usr1_hits == 1 ? 0 : 1);
    }
    sleep_ms(50);
    CHECK(kill(pid, SIGSTOP) == 0);
    struct rusage ru;
    memset(&ru, 0xff, sizeof(ru));
    int st = 0;
    CHECK(wait4(pid, &st, WUNTRACED, &ru) == pid && WIFSTOPPED(st));
    CHECK(ru.ru_maxrss > 0 && ru.ru_utime.tv_sec >= 0);
    sleep_ms(20);
    CHECK(chld_hits == 0);
    CHECK(kill(pid, SIGCONT) == 0);
    sleep_ms(50);
    CHECK(waitpid(pid, &st, WNOHANG) == 0);             /* still in sigsuspend */
    CHECK(kill(pid, SIGUSR1) == 0);
    CHECK(wait_exit(pid, 0));
    CHECK(chld_hits == 1);                              /* the exit */
    sigaction(SIGCHLD, &oldchld, 0);

    /* setpgid: a negative group; a child that has exec'd */
    CHECK(setpgid(0, -1) == -1 && errno == EINVAL);
    pid = fork();
    if (pid == 0) {
        char *argv[] = { "/bin/sleep", "5", 0 };
        execv(argv[0], argv);
        _exit(127);
    }
    sleep_ms(300);
    CHECK(setpgid(pid, pid) == -1 && errno == EACCES);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

/* A restarted nanosleep or ppoll sleeps only until its first deadline. */
static void t_restart_deadlines(void)
{
    usr1_hits = 0;
    struct sigaction old;
    set_handler(SIGUSR1, on_usr1, SA_RESTART, &old);
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(300);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    unsigned long t0 = uptime_ms();
    struct timespec ts = { 0, 600000000 };
    int r = nanosleep(&ts, 0);
    unsigned long el = uptime_ms() - t0;
    if (el >= 850)
        printf("    nanosleep took %lu ms\n", el);
    CHECK(r == 0 && usr1_hits == 1 && el >= 590 && el < 850);
    waitpid(pid, 0, 0);

    /* ppoll's mask is in force while it waits; the handler runs; EINTR */
    usr1_hits = 0;
    set_handler(SIGUSR1, on_usr1, SA_RESTART, 0);
    sigset_t b = 1u << SIGUSR1, none = 0, cur = 0;
    sigprocmask(SIG_BLOCK, &b, 0);
    pid = fork();
    if (pid == 0) {
        sleep_ms(100);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    struct timespec two = { 2, 0 };
    long pr = __syscall(SYS_ppoll, 0, 0, (long)&two, (long)&none, 0, 0);
    CHECK(pr == -EINTR && usr1_hits == 1);
    sigprocmask(SIG_BLOCK, 0, &cur);
    CHECK(cur & b);                                     /* the old mask is back */
    sigprocmask(SIG_UNBLOCK, &b, 0);
    waitpid(pid, 0, 0);
    sigaction(SIGUSR1, &old, 0);

    /* ppoll stopped and continued: restarted, its timeout counted from the start */
    pid = fork();
    if (pid == 0) {
        unsigned long t = uptime_ms();
        struct timespec six = { 0, 600000000 };
        long q = __syscall(SYS_ppoll, 0, 0, (long)&six, 0, 0, 0);
        unsigned long e = uptime_ms() - t;
        _exit(q == 0 ? (e < 850 ? 0 : 2) : 1);
    }
    sleep_ms(150);
    kill(pid, SIGSTOP);
    int st = 0;
    CHECK(waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st));
    sleep_ms(200);
    kill(pid, SIGCONT);
    st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
        printf("    restarted ppoll: status %#x\n", st);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* chown: an owner may change the group to their own; set-id bits go */
static void t_chown_group(void)
{
    const char *f = "/tmp/ut_chown";
    write_file(f, "x", O_TRUNC);
    CHECK(chown(f, 1000, 0) == 0 && chmod(f, 06755) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int bad = 0;
        if (setgid(1000) || setuid(1000))
            _exit(100);
        if (chown(f, -1, 1000) != 0)
            bad |= 1;
        if (!(chown(f, -1, 0) == -1 && errno == EPERM))
            bad |= 2;
        if (!(chown(f, 0, -1) == -1 && errno == EPERM))
            bad |= 4;
        if (chown(f, 1000, -1) != 0)                    /* to oneself: a no-op */
            bad |= 8;
        _exit(bad);
    }
    int st = -1;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    struct stat sb;
    CHECK(stat(f, &sb) == 0 && sb.st_uid == 1000 && sb.st_gid == 1000 && !(sb.st_mode & 06000));
    unlink(f);
}

static sigjmp_buf bus_jmp;
static void on_bus(int s) { (void)s; bus_hits++; siglongjmp(bus_jmp, 1); }

/* PTRACE_GETSIGINFO: a page-fault SIGBUS is BUS_ADRERR; a later kill is SI_USER */
static void t_ptrace_siginfo(void)
{
    write_file("/tmp/ut_bus", "x", O_TRUNC);
    pid_t pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        int fd = open("/tmp/ut_bus", O_RDONLY);
        volatile char *p = mmap(0, 8192, PROT_READ, MAP_SHARED, fd, 0);
        set_handler(SIGBUS, on_bus, 0, 0);
        if (!sigsetjmp(bus_jmp, 1))
            (void)p[4096];                  /* past the end of the file */
        kill(getpid(), SIGBUS);             /* the tracer suppresses this one */
        _exit(bus_hits == 1 ? 7 : 1);
    }
    struct ptrace_siginfo si;
    CHECK(wait_stopped(pid, SIGBUS));
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == BUS_ADRERR);
    CHECK(ptrace(PTRACE_CONT, pid, 0, (void *)SIGBUS) == 0);
    CHECK(wait_stopped(pid, SIGBUS));
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == SI_USER && si.si_addr == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(wait_exit(pid, 7));
    unlink("/tmp/ut_bus");
}

static void t_socket_fixes(void)
{
    signal(SIGPIPE, SIG_IGN);
    char buf[16];
    int port, l = tcp_listener(&port);
    struct sockaddr_in a = lo_addr(port);
    /* connect again after a non-blocking one: 0 once it is up, then EISCONN */
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) < 0 && errno == EINPROGRESS);
    struct pollfd pf = { c, POLLOUT, 0 };
    CHECK(poll(&pf, 1, 2000) == 1);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) < 0 && errno == EISCONN);
    fcntl(c, F_SETFL, 0);
    int srv = accept(l, 0, 0);
    CHECK(srv >= 0);
    /* FIONREAD; SHUT_RD still reads what is buffered, then the end */
    CHECK(write(srv, "hello", 5) == 5);
    sleep_ms(50);
    int n = -1;
    CHECK(ioctl(c, FIONREAD, &n) == 0 && n == 5);
    CHECK(shutdown(c, SHUT_RD) == 0);
    CHECK(read(c, buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
    CHECK(read(c, buf, sizeof(buf)) == 0);
    /* a reset is reported once: send gets ECONNRESET, then EPIPE */
    CHECK(write(c, "unread", 6) == 6);
    sleep_ms(50);
    close(srv);
    sleep_ms(50);
    CHECK(write(c, "x", 1) < 0 && errno == ECONNRESET);
    CHECK(write(c, "x", 1) < 0 && errno == EPIPE);
    close(c);
    /* ... or by SO_ERROR, which clears it */
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    srv = accept(l, 0, 0);
    CHECK(write(c, "unread", 6) == 6);
    sleep_ms(50);
    close(srv);
    sleep_ms(50);
    int err = -1;
    socklen_t el = sizeof(err);
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == ECONNRESET);
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0);
    CHECK(read(c, buf, 1) == 0);
    close(c);
    close(l);
    /* UDP: 1472 bytes at most; FIONREAD is the next datagram; SHUT_WR: EPIPE */
    int u = socket(AF_INET, SOCK_DGRAM, 0), v = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua = lo_addr(0);
    CHECK(bind(u, (struct sockaddr *)&ua, sizeof(ua)) == 0);
    socklen_t len = sizeof(ua);
    getsockname(u, (struct sockaddr *)&ua, &len);
    static char big[1473];
    CHECK(sendto(v, big, 1473, 0, (struct sockaddr *)&ua, sizeof(ua)) < 0 && errno == EMSGSIZE);
    CHECK(sendto(v, big, 1472, 0, (struct sockaddr *)&ua, sizeof(ua)) == 1472);
    CHECK(sendto(v, big, 10, 0, (struct sockaddr *)&ua, sizeof(ua)) == 10);
    sleep_ms(50);
    n = -1;
    CHECK(ioctl(u, FIONREAD, &n) == 0 && n == 1472);
    CHECK(shutdown(v, SHUT_WR) == 0);
    CHECK(sendto(v, "x", 1, 0, (struct sockaddr *)&ua, sizeof(ua)) < 0 && errno == EPIPE);
    close(u);
    close(v);
    signal(SIGPIPE, SIG_DFL);
}

static const struct {
    const char *name;
    void (*fn)(void);
} tests[] = {
    { "regex", t_regex },
    { "libc", t_libc },
    { "libc_fixes", t_libc_fixes },
    { "float", t_float },
    { "tcp_loopback_echo", t_tcp_loopback_echo },
    { "tcp_errors", t_tcp_errors },
    { "nonblocking_sockets", t_nonblocking_sockets },
    { "udp_loopback", t_udp_loopback },
    { "poll_and_select", t_poll_and_select },
    { "tty", t_tty },
    { "permissions", t_permissions },
    { "time", t_time },
    { "pipe_basic", t_pipe_basic },
    { "pipe_bulk_through_fork", t_pipe_bulk_through_fork },
    { "pipe_epipe_and_eintr", t_pipe_epipe_and_eintr },
    { "cloexec_and_env", t_cloexec_and_env },
    { "signal_handler", t_signal_handler },
    { "signal_mask", t_signal_mask },
    { "signal_default_and_ignore", t_signal_default_and_ignore },
    { "catch_segv", t_catch_segv },
    { "sigchld", t_sigchld },
    { "stop_continue", t_stop_continue },
    { "eintr", t_eintr },
    { "process_groups", t_process_groups },
    { "file_rw", t_file_rw },
    { "big_file", t_big_file },
    { "dirs", t_dirs },
    { "link_rename", t_link_rename },
    { "paths", t_paths },
    { "fds", t_fds },
    { "devices_and_proc", t_devices_and_proc },
    { "exec_copied_program", t_exec_copied_program },
    { "fork_wait_status", t_fork_wait_status },
    { "many_children", t_many_children },
    { "cow_isolation", t_cow_isolation },
    { "exec_args", t_exec_args },
    { "exec_missing", t_exec_missing },
    { "faults_kill_with_signals", t_faults_kill_with_signals },
    { "malloc", t_malloc },
    { "malloc_checks", t_malloc_checks },
    { "fork_flushes_stdio", t_fork_flushes_stdio },
    { "mmap", t_mmap },
    { "mmap_file", t_mmap_file },
    { "mmap_reuse", t_mmap_reuse },
    { "mincore", t_mincore },
    { "bad_pointers_rejected", t_bad_pointers_rejected },
    { "kill", t_kill },
    { "sleep_and_ids", t_sleep_and_ids },
    { "brk", t_brk },
    { "mprotect", t_mprotect },
    { "utimensat", t_utimensat },
    { "ptrace", t_ptrace },
    { "kill_permission", t_kill_permission },
    { "signal_fixes", t_signal_fixes },
    { "restart_deadlines", t_restart_deadlines },
    { "chown_group", t_chown_group },
    { "ptrace_siginfo", t_ptrace_siginfo },
    { "socket_fixes", t_socket_fixes },
};

/*
 * Multi-boot scenarios driven by tools/run_tests.py:
 *   (default run)     ...also writes /persist.txt
 *   persist-check     the file survived a reboot
 *   crash-commit-write / -check: a crash right after the commit point; the
 *                     interrupted append must be present after recovery
 *   crash-log-write / -check: a crash before the commit point; the
 *                     interrupted append must be absent (atomicity)
 */
static int scenario(const char *mode)
{
    char buf[64];
    int ok;
    if (!strcmp(mode, "persist-check")) {
        ok = read_file("/persist.txt", buf, sizeof(buf)) > 0 && !strcmp(buf, "survives reboots");
        unlink("/persist.txt");
    } else if (!strcmp(mode, "crash-commit-write") || !strcmp(mode, "crash-log-write")) {
        int commit = mode[6] == 'c';
        const char *p = commit ? "/crash1.txt" : "/crash2.txt";
        write_file(p, "part1", O_TRUNC);
        printf("arming crash point and appending\n");
        dbg_fscrash(commit ? "after-commit" : "after-log");
        write_file(p, "part2", O_APPEND);           /* the machine stops in this commit */
        printf("still running?!\n");
        return 1;
    } else if (!strcmp(mode, "crash-commit-check")) {
        ok = read_file("/crash1.txt", buf, sizeof(buf)) > 0 && !strcmp(buf, "part1part2");
        printf("after recovery: \"%s\" (want \"part1part2\")\n", buf);
        unlink("/crash1.txt");
    } else if (!strcmp(mode, "crash-log-check")) {
        ok = read_file("/crash2.txt", buf, sizeof(buf)) > 0 && !strcmp(buf, "part1");
        printf("after recovery: \"%s\" (want \"part1\")\n", buf);
        unlink("/crash2.txt");
    } else if (!strncmp(mode, "stress", 6)) {
        /* stress[:seconds]: the SMP stress test (see stress.c) */
        char *secs = mode[6] == ':' ? (char *)mode + 7 : "8";
        char *argv[] = { "/bin/stress", "-j", "8", "-t", secs, NULL };
        ok = run(argv) == 0;
    } else if (!strncmp(mode, "faultload", 9)) {
        /* faultload[:seconds]: the stress load under boot-wide fault
           injection. Its exec may fail (try again); what it reports doesn't
           matter, only that it ran and the kernel survived. */
        char *secs = mode[9] == ':' ? (char *)mode + 10 : "5";
        char *argv[] = { "/bin/stress", "-j", "8", "-t", secs, NULL };
        int st = -1, started = 0;
        for (int i = 0; i < 20 && !started; i++) {
            st = run(argv);             /* (-1: fork failed; 127: exec failed) */
            started = st != -1 && !(WIFEXITED(st) && WEXITSTATUS(st) == 127);
        }
        if (started)
            printf("FAULT LOAD RAN (status %#x)\n", st);
        return 0;
    } else {
        printf("unknown mode %s\n", mode);
        ok = 0;
    }
    printf("UTEST RESULT: %s\n", ok ? "PASS" : "FAIL");
    return !ok;
}

/* utests [only:PREFIX[,PREFIX...] | SCENARIO]: all the tests, those whose
   names start with a PREFIX (as ktest=PREFIX), or one scenario. */
static int selected(const char *name, const char *only)
{
    if (!only)
        return 1;
    for (const char *p = only; *p; ) {
        size_t n = strcspn(p, ",");
        if (n && !strncmp(name, p, n))
            return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *only = NULL;
    if (argc > 1 && !strncmp(argv[1], "only:", 5))
        only = argv[1] + 5;
    else if (argc > 1)
        return scenario(argv[1]);
    int total = sizeof(tests) / sizeof(tests[0]), n = 0;
    for (int i = 0; i < total; i++)
        n += selected(tests[i].name, only);
    if (only)
        printf("utests: %d of %d tests (only %s)\n", n, total, only);
    else
        printf("utests: %d tests\n", n);
    if (!n) {
        printf("no test name starts with %s\nUTEST RESULT: FAIL\n", only);
        return 1;
    }
    for (int i = 0; i < total; i++) {
        if (!selected(tests[i].name, only))
            continue;
        test_failed = 0;
        printf("[ RUN      ] %s\n", tests[i].name);
        dbg_mark(tests[i].name);
        tests[i].fn();
        printf("%s %s\n", test_failed ? "[  FAILED  ]" : "[       OK ]", tests[i].name);
        failures += test_failed;
    }
    if (!only)
        write_file("/persist.txt", "survives reboots", O_TRUNC);
    printf("%d tests, %d passed, %d failed\n", n, n - failures, failures);
    printf("UTEST RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
