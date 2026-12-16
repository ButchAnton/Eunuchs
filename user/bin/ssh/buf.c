/*
 * Buffers, base64, randomness and Ed25519 key files.
 *
 * Key files are OpenSSH's: a private key is "openssh-key-v1" in base64
 * between BEGIN/END OPENSSH PRIVATE KEY lines (unencrypted: cipher and KDF
 * "none"), and a public key is the line "ssh-ed25519 BASE64 comment", so
 * keys move between Eunuchs and other systems as they are.
 */
#include "ssh.h"
#include <crypto.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

const char *progname = "ssh";

void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", progname);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(255);
}

void random_bytes(void *p, size_t n)
{
    unsigned char *b = p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r <= 0)
            die("no random numbers: %s", strerror(errno));
        b += r;
        n -= (size_t)r;
    }
}

/* ---- building ---- */

void buf_put(struct buf *b, const void *data, size_t n)
{
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n)
            cap *= 2;
        unsigned char *p = realloc(b->p, cap);
        if (!p)
            die("out of memory");
        b->p = p;
        b->cap = cap;
    }
    if (n)
        memcpy(b->p + b->len, data, n);
    b->len += n;
}

void buf_u8(struct buf *b, unsigned v)
{
    unsigned char c = (unsigned char)v;
    buf_put(b, &c, 1);
}

void buf_u32(struct buf *b, uint32_t v)
{
    unsigned char c[4] = { (unsigned char)(v >> 24), (unsigned char)(v >> 16),
                           (unsigned char)(v >> 8), (unsigned char)v };
    buf_put(b, c, 4);
}

void buf_str(struct buf *b, const void *data, size_t n)
{
    buf_u32(b, (uint32_t)n);
    buf_put(b, data, n);
}

void buf_cstr(struct buf *b, const char *s) { buf_str(b, s, strlen(s)); }

void buf_mpint(struct buf *b, const unsigned char *be, size_t n)
{
    while (n && !*be) {
        be++;
        n--;
    }
    if (n && (*be & 0x80)) {
        buf_u32(b, (uint32_t)n + 1);
        buf_u8(b, 0);
    } else {
        buf_u32(b, (uint32_t)n);
    }
    buf_put(b, be, n);
}

void buf_clear(struct buf *b)
{
    if (b->p)
        crypto_wipe(b->p, b->len);
    b->len = 0;
}

void buf_free(struct buf *b)
{
    buf_clear(b);
    free(b->p);
    b->p = NULL;
    b->cap = 0;
}

/* ---- reading ---- */

unsigned rd_u8(struct rd *r)
{
    if (r->n < 1) {
        r->bad = true;
        return 0;
    }
    r->n--;
    return *r->p++;
}

uint32_t rd_u32(struct rd *r)
{
    if (r->n < 4) {
        r->bad = true;
        r->n = 0;
        return 0;
    }
    uint32_t v = (uint32_t)r->p[0] << 24 | (uint32_t)r->p[1] << 16 | (uint32_t)r->p[2] << 8 | r->p[3];
    r->p += 4;
    r->n -= 4;
    return v;
}

const unsigned char *rd_str(struct rd *r, uint32_t *len)
{
    uint32_t n = rd_u32(r);
    if (r->bad || n > r->n) {
        r->bad = true;
        r->n = 0;
        *len = 0;
        return (const unsigned char *)"";
    }
    const unsigned char *p = r->p;
    r->p += n;
    r->n -= n;
    *len = n;
    return p;
}

char *rd_cstr(struct rd *r)
{
    uint32_t n;
    const unsigned char *p = rd_str(r, &n);
    char *s = malloc(n + 1);
    if (!s)
        die("out of memory");
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

bool rd_streq(struct rd *r, const char *s)
{
    uint32_t n;
    const unsigned char *p = rd_str(r, &n);
    return !r->bad && n == strlen(s) && !memcmp(p, s, n);
}

/* ---- base64 ---- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *b64_encode(const unsigned char *p, size_t n, bool pad)
{
    char *s = malloc(n / 3 * 4 + 5), *o = s;
    if (!s)
        die("out of memory");
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16 | (i + 1 < n ? (unsigned)p[i + 1] << 8 : 0) |
                     (i + 2 < n ? p[i + 2] : 0);
        *o++ = B64[v >> 18 & 63];
        *o++ = B64[v >> 12 & 63];
        if (i + 1 < n)
            *o++ = B64[v >> 6 & 63];
        else if (pad)
            *o++ = '=';
        if (i + 2 < n)
            *o++ = B64[v & 63];
        else if (pad)
            *o++ = '=';
    }
    *o = 0;
    return s;
}

/* Decode, skipping white space; -1 on a bad character or no room. */
long b64_decode(unsigned char *out, size_t cap, const char *s, size_t n)
{
    unsigned v = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t')
            continue;
        const char *k = strchr(B64, c);
        if (!k || !c)
            return -1;
        v = v << 6 | (unsigned)(k - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap)
                return -1;
            out[o++] = (unsigned char)(v >> bits);
        }
    }
    return (long)o;
}

/* ---- keys ---- */

void key_blob(struct buf *b, const unsigned char pk[32])
{
    buf_cstr(b, "ssh-ed25519");
    buf_str(b, pk, 32);
}

bool blob_key(const unsigned char *blob, size_t n, unsigned char pk[32])
{
    struct rd r = { blob, n, false };
    if (!rd_streq(&r, "ssh-ed25519"))
        return false;
    uint32_t len;
    const unsigned char *p = rd_str(&r, &len);
    if (r.bad || len != 32 || r.n)
        return false;
    memcpy(pk, p, 32);
    return true;
}

char *key_fingerprint(const unsigned char pk[32])
{
    struct buf b = { 0 };
    unsigned char h[32];
    key_blob(&b, pk);
    sha256(b.p, b.len, h);
    buf_free(&b);
    char *e = b64_encode(h, 32, false), *s = malloc(strlen(e) + 8);
    if (!s)
        die("out of memory");
    strcpy(s, "SHA256:");
    strcat(s, e);
    free(e);
    return s;
}

char *key_public_line(const unsigned char pk[32], const char *comment)
{
    struct buf b = { 0 };
    key_blob(&b, pk);
    char *e = b64_encode(b.p, b.len, true);
    buf_free(&b);
    size_t n = strlen(e) + strlen(comment) + 16;
    char *s = malloc(n);
    if (!s)
        die("out of memory");
    snprintf(s, n, "ssh-ed25519 %s%s%s", e, *comment ? " " : "", comment);
    free(e);
    return s;
}

/* "ssh-ed25519 BASE64 [comment]", possibly after options (authorized_keys
   lines may start with them; any are ignored). */
bool parse_public_line(const char *line, unsigned char pk[32])
{
    const char *t = strstr(line, "ssh-ed25519 ");
    if (!t)
        return false;
    t += 12;
    while (*t == ' ')
        t++;
    size_t n = strcspn(t, " \t\r\n");
    unsigned char blob[128];
    long len = b64_decode(blob, sizeof(blob), t, n);
    return len > 0 && blob_key(blob, (size_t)len, pk);
}

static const char BEGIN[] = "-----BEGIN OPENSSH PRIVATE KEY-----";
static const char END[] = "-----END OPENSSH PRIVATE KEY-----";

int key_load(const char *path, struct key *k, char *err, size_t errlen)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    char text[4096];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = 0;
    char *a = strstr(text, BEGIN), *z = strstr(text, END);
    if (!a || !z || z < a) {
        snprintf(err, errlen, "%s: not an OpenSSH private key", path);
        return -1;
    }
    a += sizeof(BEGIN) - 1;
    unsigned char bin[2048];
    long len = b64_decode(bin, sizeof(bin), a, (size_t)(z - a));
    struct rd r = { bin, len > 0 ? (size_t)len : 0, false };
    if (len < 15 || memcmp(bin, "openssh-key-v1", 15)) {
        snprintf(err, errlen, "%s: not an OpenSSH private key", path);
        return -1;
    }
    r.p += 15;
    r.n -= 15;
    if (!rd_streq(&r, "none") || !rd_streq(&r, "none")) {
        snprintf(err, errlen, "%s: encrypted keys (with a passphrase) are not supported", path);
        return -1;
    }
    uint32_t l;
    rd_str(&r, &l);                     /* kdf options */
    if (rd_u32(&r) != 1) {
        snprintf(err, errlen, "%s: more than one key", path);
        return -1;
    }
    rd_str(&r, &l);                     /* the public key */
    const unsigned char *priv = rd_str(&r, &l);
    struct rd p = { priv, l, false };
    uint32_t c1 = rd_u32(&p), c2 = rd_u32(&p);
    if (r.bad || p.bad || c1 != c2 || !rd_streq(&p, "ssh-ed25519")) {
        snprintf(err, errlen, "%s: not an Ed25519 key (only those are supported)", path);
        return -1;
    }
    const unsigned char *pk = rd_str(&p, &l);
    if (l != 32)
        p.bad = true;
    const unsigned char *sk = rd_str(&p, &l);
    if (l != 64)
        p.bad = true;
    char *comment = rd_cstr(&p);
    if (p.bad) {
        free(comment);
        snprintf(err, errlen, "%s: damaged key file", path);
        return -1;
    }
    memcpy(k->seed, sk, 32);
    memcpy(k->pk, pk, 32);
    snprintf(k->comment, sizeof(k->comment), "%s", comment);
    free(comment);
    crypto_wipe(bin, sizeof(bin));
    crypto_wipe(text, sizeof(text));
    unsigned char check[32];
    ed25519_public(check, k->seed);
    if (!crypto_eq(check, k->pk, 32)) {
        snprintf(err, errlen, "%s: the public key does not match the private key", path);
        return -1;
    }
    return 0;
}

int key_save(const char *path, const struct key *k)
{
    struct buf b = { 0 }, priv = { 0 };
    uint32_t check;
    random_bytes(&check, sizeof(check));
    buf_put(&b, "openssh-key-v1", 15);
    buf_cstr(&b, "none");
    buf_cstr(&b, "none");
    buf_str(&b, "", 0);
    buf_u32(&b, 1);
    struct buf pub = { 0 };
    key_blob(&pub, k->pk);
    buf_str(&b, pub.p, pub.len);
    buf_free(&pub);
    buf_u32(&priv, check);
    buf_u32(&priv, check);
    buf_cstr(&priv, "ssh-ed25519");
    buf_str(&priv, k->pk, 32);
    unsigned char sk[64];
    memcpy(sk, k->seed, 32);
    memcpy(sk + 32, k->pk, 32);
    buf_str(&priv, sk, 64);
    crypto_wipe(sk, sizeof(sk));
    buf_cstr(&priv, k->comment);
    for (unsigned i = 1; priv.len % 8; i++)
        buf_u8(&priv, i);
    buf_str(&b, priv.p, priv.len);
    buf_free(&priv);
    char *e = b64_encode(b.p, b.len, true);
    buf_free(&b);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -1;
    fchmod(fd, 0600);
    FILE *f = fdopen(fd, "w");
    fprintf(f, "%s\n", BEGIN);
    for (size_t i = 0; e[i]; i += 70)
        fprintf(f, "%.70s\n", e + i);
    fprintf(f, "%s\n", END);
    crypto_wipe(e, strlen(e));
    free(e);
    if (fclose(f))
        return -1;

    char pubpath[512];
    snprintf(pubpath, sizeof(pubpath), "%s.pub", path);
    f = fopen(pubpath, "w");
    if (!f)
        return -1;
    char *line = key_public_line(k->pk, k->comment);
    fprintf(f, "%s\n", line);
    free(line);
    return fclose(f) ? -1 : 0;
}
