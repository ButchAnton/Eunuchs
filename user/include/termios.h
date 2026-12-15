#ifndef _TERMIOS_H
#define _TERMIOS_H

/* The terminal interface (POSIX): the modes, speeds, line control and the
   window size. The flag values are Linux's (uapi/termios.h). */

#include <uapi/termios.h>
#include <unistd.h>

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

int tcgetattr(int fd, struct termios *t);
int tcsetattr(int fd, int when, const struct termios *t);
void cfmakeraw(struct termios *t);
speed_t cfgetispeed(const struct termios *t);
speed_t cfgetospeed(const struct termios *t);
int cfsetispeed(struct termios *t, speed_t speed);
int cfsetospeed(struct termios *t, speed_t speed);
int cfsetspeed(struct termios *t, speed_t speed);
int tcflush(int fd, int queue);          /* TCIFLUSH, TCOFLUSH, TCIOFLUSH */
int tcdrain(int fd);
int tcflow(int fd, int action);          /* TCOOFF, TCOON, TCIOFF, TCION */
int tcsendbreak(int fd, int duration);
pid_t tcgetsid(int fd);
pid_t tcgetpgrp(int fd);
int tcsetpgrp(int fd, pid_t pgrp);
int tcgetwinsize(int fd, struct winsize *ws);
int tcsetwinsize(int fd, const struct winsize *ws);
int isatty(int fd);
int ioctl(int fd, unsigned long req, ...);

#endif
