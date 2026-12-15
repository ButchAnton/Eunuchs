#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H

/* ioctl() and the terminal requests (TIOCGWINSZ, FIONREAD, ...). */

#include <uapi/termios.h>

int ioctl(int fd, unsigned long req, ...);

#endif
