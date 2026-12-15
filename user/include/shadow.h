#ifndef _SHADOW_H
#define _SHADOW_H

/* /etc/shadow: name:hash:lastchg:min:max:warn:inactive:expire:flag, readable
   only by root. An empty hash: no password; one starting with ! or *: the
   password is locked. Days count from 1970; -1 for an empty field. */
struct spwd {
    char *sp_namp;
    char *sp_pwdp;
    long sp_lstchg;
    long sp_min;
    long sp_max;
    long sp_warn;
    long sp_inact;
    long sp_expire;
    unsigned long sp_flag;
};

struct spwd *getspnam(const char *name);
void setspent(void);
struct spwd *getspent(void);
void endspent(void);

#endif
