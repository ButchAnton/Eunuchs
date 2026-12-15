#ifndef _UTMP_H
#define _UTMP_H

#include <sys/types.h>

/* Who is logged in (/var/run/utmp, one record per terminal) and the
   history of logins and logouts (/var/log/wtmp, appended to). */
#define UTMP_FILE "/var/run/utmp"
#define WTMP_FILE "/var/log/wtmp"

#define EMPTY         0
#define BOOT_TIME     2
#define INIT_PROCESS  5
#define LOGIN_PROCESS 6
#define USER_PROCESS  7
#define DEAD_PROCESS  8
#define SHUTDOWN_TIME 9                 /* (wtmp only) */

#define UT_LINESIZE 16
#define UT_NAMESIZE 32
#define UT_HOSTSIZE 64

struct utmp {
    short ut_type;
    pid_t ut_pid;
    char ut_line[UT_LINESIZE];          /* "console" (no "/dev/") */
    char ut_user[UT_NAMESIZE];
    char ut_host[UT_HOSTSIZE];
    long ut_time;                       /* seconds since 1970 */
};

void setutent(void);
struct utmp *getutent(void);
void endutent(void);
/* Write UT over the record for the same line (or pid), else add it. */
struct utmp *pututline(const struct utmp *ut);
/* Append UT to the history file FILE. */
void updwtmp(const char *file, const struct utmp *ut);

int login_tty(int fd);             /* pty.c */

#endif
