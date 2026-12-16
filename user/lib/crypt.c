/*
 * crypt(3): SHA-256 password hashing, "$5$" (Ulrich Drepper's SHA-crypt, as
 * in glibc and `openssl passwd -5`): crypt(key, "$5$[rounds=N$]salt") gives
 * "$5$[rounds=N$]salt$<43 characters>". Salts are up to 16 characters;
 * rounds default to 5000 (1000 to 999999999). Other methods (DES, MD5,
 * SHA-512) are not supported: crypt returns NULL with errno EINVAL.
 */
#include <crypt.h>
#include <crypto.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char b64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char *put64(char *o, unsigned b2, unsigned b1, unsigned b0, int n)
{
    unsigned w = b2 << 16 | b1 << 8 | b0;
    while (n-- > 0) {
        *o++ = b64[w & 0x3f];
        w >>= 6;
    }
    return o;
}

/* Add the 32-byte digest D to S, repeated to cover LEN bytes. */
static void add_repeated(struct sha256 *s, const unsigned char *d, size_t len)
{
    for (; len > 32; len -= 32)
        sha256_add(s, d, 32);
    sha256_add(s, d, len);
}

char *crypt(const char *key, const char *setting)
{
    static char out[128];
    if (!key || !setting || strncmp(setting, "$5$", 3) != 0) {
        errno = EINVAL;
        return 0;
    }
    const char *salt = setting + 3;
    unsigned long rounds = 5000;
    int custom = 0;
    if (!strncmp(salt, "rounds=", 7)) {
        char *end;
        unsigned long r = strtoul(salt + 7, &end, 10);
        if (*end == '$') {
            rounds = r < 1000 ? 1000 : r > 999999999 ? 999999999 : r;
            custom = 1;
            salt = end + 1;
        }
    }
    size_t sl = strcspn(salt, "$");
    if (sl > 16)
        sl = 16;
    size_t kl = strlen(key);

    struct sha256 c;
    unsigned char a[32], b[32], dp[32], ds[32];
    sha256_init(&c);                    /* B = key salt key */
    sha256_add(&c, key, kl);
    sha256_add(&c, salt, sl);
    sha256_add(&c, key, kl);
    sha256_done(&c, b);

    sha256_init(&c);                    /* A = key salt B... (bits of the key length) */
    sha256_add(&c, key, kl);
    sha256_add(&c, salt, sl);
    add_repeated(&c, b, kl);
    for (size_t n = kl; n > 0; n >>= 1) {
        if (n & 1)
            sha256_add(&c, b, 32);
        else
            sha256_add(&c, key, kl);
    }
    sha256_done(&c, a);

    sha256_init(&c);                    /* P: key, kl times */
    for (size_t i = 0; i < kl; i++)
        sha256_add(&c, key, kl);
    sha256_done(&c, dp);
    sha256_init(&c);                    /* S: salt, 16 + A[0] times */
    for (int i = 0; i < 16 + a[0]; i++)
        sha256_add(&c, salt, sl);
    sha256_done(&c, ds);

    unsigned char *p = malloc(kl + 1), s[16];
    if (!p)
        return 0;
    for (size_t i = 0; i < kl; i++)
        p[i] = dp[i % 32];
    for (size_t i = 0; i < sl; i++)
        s[i] = ds[i % 32];

    for (unsigned long r = 0; r < rounds; r++) {
        sha256_init(&c);
        if (r & 1)
            sha256_add(&c, p, kl);
        else
            sha256_add(&c, a, 32);
        if (r % 3)
            sha256_add(&c, s, sl);
        if (r % 7)
            sha256_add(&c, p, kl);
        if (r & 1)
            sha256_add(&c, a, 32);
        else
            sha256_add(&c, p, kl);
        sha256_done(&c, a);
    }
    memset(p, 0, kl);
    free(p);

    char *o = out;
    o += snprintf(o, 32, custom ? "$5$rounds=%lu$" : "$5$", rounds);
    memcpy(o, salt, sl);
    o += sl;
    *o++ = '$';
    static const unsigned char order[10][3] = {
        { 0, 10, 20 }, { 21, 1, 11 }, { 12, 22, 2 }, { 3, 13, 23 }, { 24, 4, 14 },
        { 15, 25, 5 }, { 6, 16, 26 }, { 27, 7, 17 }, { 18, 28, 8 }, { 9, 19, 29 },
    };
    for (int i = 0; i < 10; i++)
        o = put64(o, a[order[i][0]], a[order[i][1]], a[order[i][2]], 4);
    o = put64(o, 0, a[31], a[30], 3);
    *o = 0;
    memset(a, 0, sizeof(a));
    return out;
}

/* A new "$5$" setting with a random 16-character salt (from /dev/urandom if
   there is one, else the clock and pid): for passwd and useradd. */
char *crypt_gensalt_sha256(void)
{
    static char setting[3 + 16 + 2];
    unsigned char r[16];
    FILE *f = fopen("/dev/urandom", "re");
    size_t got = f ? fread(r, 1, sizeof(r), f) : 0;
    if (f)
        fclose(f);
    if (got < sizeof(r)) {
        struct sha256 c;
        unsigned char d[32];
        struct timespec t[2];
        clock_gettime(CLOCK_REALTIME, &t[0]);
        clock_gettime(CLOCK_MONOTONIC, &t[1]);
        long seed[6] = { t[0].tv_sec, t[0].tv_nsec, t[1].tv_sec, t[1].tv_nsec, (long)getpid(), (long)&t };
        sha256_init(&c);
        sha256_add(&c, seed, sizeof(seed));
        sha256_done(&c, d);
        memcpy(r, d, sizeof(r));
    }
    char *o = setting;
    *o++ = '$', *o++ = '5', *o++ = '$';
    for (int i = 0; i < 16; i++)
        *o++ = b64[r[i] & 0x3f];
    *o++ = '$';
    *o = 0;
    return setting;
}
