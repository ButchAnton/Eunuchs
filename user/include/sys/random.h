#ifndef _SYS_RANDOM_H
#define _SYS_RANDOM_H
/* getrandom(2): bytes from the kernel's generator (never blocks). */
#include <sys/types.h>

#define GRND_NONBLOCK 1
#define GRND_RANDOM   2

ssize_t getrandom(void *buf, size_t n, unsigned flags);

#endif
