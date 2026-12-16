/*
 * init (pid 1): single- and multi-user modes, logins, and shutting down.
 *
 *   init                multi-user: run /etc/rc, then a login on the
 *                       console, again each time the session ends
 *   init -s             (or `single` on the kernel command line) first a
 *                       single-user root shell; exiting it goes multi-user
 *   init PROG ARGS...   run PROG on the console instead of logins (and
 *                       again when it exits); no /etc/rc
 *   init -1 PROG ARGS   run PROG once and exit with its status (make test;
 *                       the kernel then powers off)
 *
 * Run as a command by root (init is then not pid 1), `init s` asks init to
 * go single-user, `init 0` to power off and `init 6` to reboot.
 *
 * Each login (and the single-user shell) is a session of its own, the
 * console its controlling terminal; when the session's leader exits the
 * kernel hangs up its foreground job, and init marks the login's /var/run/
 * utmp record dead and adds a logout record to /var/log/wtmp. /etc/rc runs
 * in a session of its own without a terminal, so the daemons it starts
 * live on after logins end.
 *
 * Signals: SIGTERM asks for single-user mode (what `init s` sends),
 * SIGUSR1 for a reboot and SIGUSR2 for power off (shutdown, reboot and
 * poweroff). Leaving multi-user mode runs /etc/rc.shutdown first;
 * then init hangs up and terminates every other process (SIGHUP, SIGTERM,
 * SIGCONT), gives them a few seconds, and kills what is left. For a reboot
 * or power off it then syncs and calls reboot(2).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

#define GRACE_MS 5000                       /* after SIGTERM, before SIGKILL */

static volatile int going_down;             /* 0, SIGUSR1 (reboot) or SIGUSR2 (power off) */
static volatile int to_single;              /* SIGTERM: go single-user */
static int multi;                           /* /etc/rc has run: in multi-user mode */

static void on_signal(int sig)
{
    if (sig == SIGTERM)
        to_single = 1;
    else
        going_down = sig;
}

static void on_child(int sig)
{
    (void)sig;                              /* only to end sigsuspend */
}

enum { SAME_SESSION, LOGIN_SESSION, NO_TERMINAL };

static pid_t start(char **argv, int how)
{
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        signal(SIGUSR1, SIG_DFL);
        signal(SIGUSR2, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        sigprocmask(SIG_SETMASK, &none, 0);
        if (how != SAME_SESSION)
            setsid();                       /* (no controlling terminal) */
        if (how == LOGIN_SESSION) {
            ioctl(0, TIOCSCTTY, 1);         /* the console is this session's (1: take it from init's) */
            tcsetpgrp(0, getpid());
        }
        if (how == NO_TERMINAL) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd >= 0 && fd != 0) {
                dup2(fd, 0);
                close(fd);
            }
        }
        execv(argv[0], argv);
        eprintf("init: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    return pid;
}

/* Reap every child that has exited; 1 if none are left. */
static int reap(void)
{
    for (;;) {
        pid_t w = waitpid(-1, 0, WNOHANG);
        if (w < 0)
            return errno == ECHILD;
        if (w == 0)
            return 0;
    }
}

static void record(int type, const char *user)
{
    struct utmp u;
    memset(&u, 0, sizeof(u));
    u.ut_type = (short)type;
    snprintf(u.ut_line, sizeof(u.ut_line), "~");
    snprintf(u.ut_user, sizeof(u.ut_user), "%s", user);
    u.ut_time = (long)time(0);
    updwtmp(WTMP_FILE, &u);
    if (type == BOOT_TIME) {
        setutent();
        pututline(&u);
        endutent();
    }
}

/* A login session (led by PID) ended: its utmp record is dead, and wtmp
   has the logout. */
static void logged_out(pid_t pid)
{
    struct utmp *u;
    setutent();
    while ((u = getutent()))
        if (u->ut_type == USER_PROCESS && u->ut_pid == pid) {
            struct utmp d = *u;
            d.ut_type = DEAD_PROCESS;
            d.ut_time = (long)time(0);
            memset(d.ut_user, 0, sizeof(d.ut_user));
            pututline(&d);
            updwtmp(WTMP_FILE, &d);
            break;
        }
    endutent();
}

/* Run an rc script (if it exists) and wait for it, reaping as we go. */
static void run_rc(const char *path, const char *arg)
{
    if (access(path, R_OK) != 0)
        return;
    char *argv[] = { "/bin/esh", (char *)path, (char *)arg, 0 };
    pid_t pid = start(argv, NO_TERMINAL);
    int st;
    for (;;) {
        pid_t w = waitpid(-1, &st, 0);
        if (w == pid || (w < 0 && errno == ECHILD))
            break;
    }
}

/* Every other process: hung up, asked to terminate, then killed. */
static void kill_all(void)
{
    if (kill(-1, SIGHUP) == 0) {
        kill(-1, SIGTERM);
        kill(-1, SIGCONT);                  /* stopped jobs must run to die */
        unsigned long until = uptime_ms() + GRACE_MS;
        while (!reap() && uptime_ms() < until)
            sleep_ms(50);
        if (!reap()) {
            printf("init: killing the processes that are left\n");
            kill(-1, SIGKILL);
            until = uptime_ms() + GRACE_MS;
            while (!reap() && uptime_ms() < until)
                sleep_ms(50);
        }
    }
}

/* Leave multi-user mode: /etc/rc.shutdown, then everyone goes. */
static void leave_multi(void)
{
    if (multi)
        run_rc("/etc/rc.shutdown", 0);
    multi = 0;
    kill_all();
    /* the logins that were on are over */
    struct utmp *u;
    setutent();
    while ((u = getutent()))
        if (u->ut_type == USER_PROCESS)
            logged_out(u->ut_pid);
    endutent();
}

static void shut_down(void)
{
    int rb = going_down == SIGUSR1;
    printf("init: %s\n", rb ? "rebooting" : "powering off");
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    leave_multi();
    record(SHUTDOWN_TIME, "shutdown");
    sync();
    reboot(rb ? RB_AUTOBOOT : RB_POWER_OFF);
    eprintf("init: reboot: %s\n", strerror(errno));
    for (;;)
        pause();
}

/* `single` (or -s) on the kernel command line? */
static int single_on_cmdline(void)
{
    char buf[512];
    int fd = open("/proc/cmdline", O_RDONLY);
    long n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0)
        close(fd);
    if (n <= 0)
        return 0;
    buf[n] = 0;
    for (char *w = strtok(buf, " \n"); w; w = strtok(0, " \n")) {
        if (!strcmp(w, "--"))
            break;                          /* (init's own arguments follow) */
        if (!strcmp(w, "single") || !strcmp(w, "-s") || !strcmp(w, "S"))
            return 1;
    }
    return 0;
}

/* init as a command: tell pid 1 what to do. */
static int telinit(int argc, char **argv)
{
    int sig = 0;
    if (argc == 2 && (!strcmp(argv[1], "s") || !strcmp(argv[1], "S") || !strcmp(argv[1], "1")))
        sig = SIGTERM;
    else if (argc == 2 && !strcmp(argv[1], "0"))
        sig = SIGUSR2;
    else if (argc == 2 && !strcmp(argv[1], "6"))
        sig = SIGUSR1;
    if (!sig) {
        eprintf("usage: init s | 0 | 6   (single-user, power off, reboot)\n");
        return 2;
    }
    if (kill(1, sig) < 0) {
        eprintf("init: %s\n", errno == EPERM ? "only root may change the mode" : strerror(errno));
        return 1;
    }
    return 0;
}

/* Wait for CHILD to exit (reaping orphans meanwhile); 0 when it has, -1 if
   a signal asks init to change mode first. */
static int wait_for(pid_t child, int *st)
{
    for (;;) {
        if (going_down || to_single)
            return -1;
        pid_t w = waitpid(-1, st, WNOHANG);
        if (w == 0 || (w < 0 && errno == EINTR)) {
            sigset_t none;
            sigemptyset(&none);
            sigsuspend(&none);
            continue;
        }
        if (w < 0 || w == child)
            return 0;
    }
}

int main(int argc, char **argv)
{
    if (getpid() != 1)
        return telinit(argc, argv);
    int once = argc > 1 && !strcmp(argv[1], "-1");
    int single = argc > 1 && !strcmp(argv[1], "-s");
    int first = once || single ? 2 : 1;
    char **prog = argc > first ? argv + first : 0;   /* a program instead of logins */
    single = single || (!prog && single_on_cmdline());

    /* The signals that matter are blocked except in sigsuspend, so one that
       comes just before init goes to sleep still wakes it. */
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, 0);
    signal(SIGUSR1, on_signal);
    signal(SIGUSR2, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGCHLD, on_child);

    if (prog) {                             /* the old way: one program, restarted */
        printf("init: pid %d, running %s%s\n", getpid(), prog[0], once ? " once" : "");
        for (;;) {
            pid_t child = start(prog, SAME_SESSION);
            int st;
            if (wait_for(child, &st) < 0) {
                if (going_down)
                    shut_down();
                to_single = 0;              /* (no modes here) */
                continue;
            }
            if (once)
                return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            printf("init: %s (pid %d) %s %d; restarting\n", prog[0], child,
                   WIFEXITED(st) ? "exited with status" : "killed by signal",
                   WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
            sleep_ms(200);
        }
    }

    printf("init: pid %d, %s mode\n", getpid(), single ? "single-user" : "multi-user");
    int fd = open(UTMP_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);   /* no one is on yet */
    if (fd >= 0)
        close(fd);
    record(BOOT_TIME, "reboot");
    for (;;) {
        if (single) {
            printf("init: single-user mode; exit the shell to go multi-user\n");
            char *sh[] = { "/bin/esh", "-l", 0 };
            setenv("HOME", "/", 1);
            setenv("USER", "root", 1);
            setenv("LOGNAME", "root", 1);
            pid_t child = start(sh, LOGIN_SESSION);
            int st;
            if (wait_for(child, &st) < 0) {
                if (going_down)
                    shut_down();
                to_single = 0;              /* (already single-user) */
                kill(child, SIGHUP);
                continue;
            }
            single = 0;
        }
        if (!multi) {
            printf("init: multi-user mode\n");
            run_rc("/etc/rc", "multiuser");
            multi = 1;
            if (going_down)
                shut_down();
        }
        char *login[] = { "/bin/login", 0 };
        pid_t child = start(login, LOGIN_SESSION);
        int st;
        int r = wait_for(child, &st);
        if (r == 0)
            logged_out(child);
        if (going_down)
            shut_down();
        if (to_single) {
            to_single = 0;
            printf("init: going single-user\n");
            leave_multi();
            single = 1;
            continue;
        }
        sleep_ms(200);                      /* (a login that fails at once is not a busy loop) */
    }
}
