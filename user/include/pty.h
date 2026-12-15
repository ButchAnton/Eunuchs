#ifndef _PTY_H
#define _PTY_H
/* Pseudo-terminals: openpty and forkpty (BSD; see openpty(3)). */
#include <termios.h>
#include <sys/types.h>

int openpty(int *master, int *slave, char *name, const struct termios *t,
            const struct winsize *ws);
pid_t forkpty(int *master, char *name, const struct termios *t, const struct winsize *ws);
int login_tty(int fd);

#endif
