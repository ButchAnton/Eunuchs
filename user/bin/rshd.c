/*
 * rshd [-p port]: remote logins (default port 23; make run forwards
 * localhost:2323 on the Mac to it: `nc localhost 2323`). Each connection
 * runs /bin/login -h ADDRESS in a session of its own, with the socket as
 * stdin, stdout and stderr; the user's shell follows. There is no terminal
 * (the client echoes what you type, passwords too) and no encryption: this
 * is for a VM on your own machine. When a session ends its /var/run/utmp
 * record is marked dead and /var/log/wtmp gets the logout.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

static void on_child(int sig)
{
    (void)sig;                          /* only to interrupt accept, so we reap */
}

/* Session PID ended: its utmp record is dead; wtmp has the logout. */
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

int main(int argc, char **argv)
{
    int port = 23;
    if (argc > 2 && !strcmp(argv[1], "-p"))
        port = atoi(argv[2]);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 4) < 0) {
        eprintf("rshd: port %d: %s\n", port, strerror(errno));
        return 1;
    }
    printf("rshd: remote shell on port %d\n", port);
    fflush_stdout();
    signal(SIGCHLD, on_child);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(s, (struct sockaddr *)&peer, &pl);
        pid_t w;
        while ((w = waitpid(-1, 0, WNOHANG)) > 0)
            logged_out(w);
        if (c < 0)
            continue;
        printf("rshd: connection from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        fflush_stdout();
        if (fork() == 0) {
            close(s);
            dup2(c, 0);
            dup2(c, 1);
            dup2(c, 2);
            if (c > 2)
                close(c);
            setsid();                   /* no terminal: passwords come from the socket */
            const char *hello = "Eunuchs remote login. Type 'exit' to leave.\n";
            write(1, hello, strlen(hello));
            char *login[] = { "login", "-h", inet_ntoa(peer.sin_addr), NULL };
            execv("/bin/login", login);
            eprintf("rshd: cannot run /bin/login: %s\n", strerror(errno));
            _exit(127);
        }
        close(c);
    }
}
