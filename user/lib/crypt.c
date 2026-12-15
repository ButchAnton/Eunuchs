/*
 * crypt(3): SHA-256 password hashing, "$5$" (Ulrich Drepper's SHA-crypt, as
 * in glibc and `openssl passwd -5`): crypt(key, "$5$[rounds=N$]salt") gives
 * "$5$[rounds=N$]salt$<43 characters>". Salts are up to 16 characters;
 * rounds default to 5000 (1000 to 999999999). Other methods (DES, MD5,
 * SHA-512) are not supported: crypt returns NULL with errno EINVAL.
 */
#include <crypt.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- SHA-256 ---- */

struct sha256 {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    int n;
};

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(struct sha256 *s, const unsigned char *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d;
    s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void sha256_init(struct sha256 *s)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->n = 0;
}

static void sha256_add(struct sha256 *s, const void *data, size_t len)
{
    const unsigned char *p = data;
    s->len += len;
    while (len) {
        size_t k = 64 - (size_t)s->n;
        if (k > len)
            k = len;
        memcpy(s->buf + s->n, p, k);
        s->n += (int)k;
        p += k;
        len -= k;
        if (s->n == 64) {
            sha256_block(s, s->buf);
            s->n = 0;
        }
    }
}

static void sha256_done(struct sha256 *s, unsigned char out[32])
{
    uint64_t bits = s->len * 8;
    unsigned char pad = 0x80;
    sha256_add(s, &pad, 1);
    pad = 0;
    while (s->n != 56)
        sha256_add(s, &pad, 1);
    unsigned char l[8];
    for (int i = 0; i < 8; i++)
        l[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_add(s, l, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (unsigned char)(s->h[i] >> 24);
        out[4 * i + 1] = (unsigned char)(s->h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(s->h[i] >> 8);
        out[4 * i + 3] = (unsigned char)s->h[i];
    }
}

/* ---- SHA-crypt ---- */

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
