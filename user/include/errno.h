#ifndef _ERRNO_H
#define _ERRNO_H

#include <uapi/errno.h>

/* Other names for the same errors (as on Linux). */
#define EWOULDBLOCK EAGAIN
#define ENOTSUP     EOPNOTSUPP

extern int errno;
char *strerror(int err);

#endif
