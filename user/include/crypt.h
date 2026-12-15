#ifndef _CRYPT_H
#define _CRYPT_H

/* SHA-256 password hashing ("$5$"); see crypt(3). */
char *crypt(const char *key, const char *setting);
/* A fresh "$5$<16 random characters>$" setting for crypt. */
char *crypt_gensalt_sha256(void);

#endif
