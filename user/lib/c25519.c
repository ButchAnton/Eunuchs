/*
 * X25519 (RFC 7748) and Ed25519 (RFC 8032), after TweetNaCl.
 *
 * A field element mod p = 2^255 - 19 is sixteen 16-bit limbs held in int64s
 * (gf), so the products fit without 128-bit arithmetic (tcc has none on
 * RISC-V). Points on the Edwards curve are extended coordinates (X, Y, Z,
 * T). Everything runs in constant time with respect to secrets except the
 * verifier, which only handles public data. The curve constants (d, 2d,
 * sqrt(-1) and the base point) are computed once at first use rather than
 * written out.
 */
#include <crypto.h>
#include <string.h>

typedef int64_t gf[16];

static gf D, D2, I, BX, BY;
static int ready;

static void set(gf r, const gf a)
{
    for (int i = 0; i < 16; i++)
        r[i] = a[i];
}

static void car(gf o)
{
    for (int i = 0; i < 16; i++) {
        o[i] += (int64_t)1 << 16;
        int64_t c = o[i] >> 16;
        if (i < 15)
            o[i + 1] += c - 1;
        else
            o[0] += 38 * (c - 1);
        o[i] -= c * 65536;
    }
}

static void sel(gf p, gf q, int b)
{
    int64_t c = ~((int64_t)b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack(unsigned char o[32], const gf n)
{
    gf m, t;
    set(t, n);
    car(t);
    car(t);
    car(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (unsigned char)(t[i] & 0xff);
        o[2 * i + 1] = (unsigned char)(t[i] >> 8);
    }
}

static int neq(const gf a, const gf b)
{
    unsigned char c[32], d[32];
    pack(c, a);
    pack(d, b);
    return !crypto_eq(c, d, 32);
}

static int parity(const gf a)
{
    unsigned char d[32];
    pack(d, a);
    return d[0] & 1;
}

static void unpack(gf o, const unsigned char n[32])
{
    for (int i = 0; i < 16; i++)
        o[i] = n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

static void add(gf o, const gf a, const gf b)
{
    for (int i = 0; i < 16; i++)
        o[i] = a[i] + b[i];
}

static void sub(gf o, const gf a, const gf b)
{
    for (int i = 0; i < 16; i++)
        o[i] = a[i] - b[i];
}

static void mul(gf o, const gf a, const gf b)
{
    int64_t t[31];
    for (int i = 0; i < 31; i++)
        t[i] = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++)
        t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++)
        o[i] = t[i];
    car(o);
    car(o);
}

static void sqr(gf o, const gf a) { mul(o, a, a); }

/* a^e for an exponent given as 32 little-endian bytes */
static void power(gf o, const gf a, const unsigned char e[32])
{
    gf c = { 1 };
    for (int i = 255; i >= 0; i--) {
        sqr(c, c);
        if ((e[i / 8] >> (i & 7)) & 1)
            mul(c, c, a);
    }
    set(o, c);
}

static void inv(gf o, const gf a)
{
    gf c;
    set(c, a);
    for (int i = 253; i >= 0; i--) {    /* a^(p-2) */
        sqr(c, c);
        if (i != 2 && i != 4)
            mul(c, c, a);
    }
    set(o, c);
}

static void pow2523(gf o, const gf a)
{
    gf c;
    set(c, a);
    for (int i = 250; i >= 0; i--) {    /* a^((p-5)/8) */
        sqr(c, c);
        if (i != 1)
            mul(c, c, a);
    }
    set(o, c);
}

/* ---- X25519 ---- */

void x25519(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32])
{
    static const gf k121665 = { 0xdb41, 1 };
    unsigned char z[32];
    gf x, a, b, c, d, e, f;
    memcpy(z, scalar, 32);
    z[31] = (unsigned char)((z[31] & 127) | 64);
    z[0] &= 248;
    unpack(x, point);
    for (int i = 0; i < 16; i++) {
        b[i] = x[i];
        a[i] = c[i] = d[i] = 0;
    }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; i--) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel(a, b, r);
        sel(c, d, r);
        add(e, a, c);
        sub(a, a, c);
        add(c, b, d);
        sub(b, b, d);
        sqr(d, e);
        sqr(f, a);
        mul(a, c, a);
        mul(c, b, e);
        add(e, a, c);
        sub(a, a, c);
        sqr(b, a);
        sub(c, d, f);
        mul(a, c, k121665);
        add(a, a, d);
        mul(c, c, a);
        mul(a, d, f);
        mul(d, b, x);
        sqr(b, e);
        sel(a, b, r);
        sel(c, d, r);
    }
    inv(c, c);
    mul(a, a, c);
    pack(out, a);
    crypto_wipe(z, sizeof(z));
}

void x25519_base(unsigned char out[32], const unsigned char scalar[32])
{
    static const unsigned char nine[32] = { 9 };
    x25519(out, scalar, nine);
}

/* ---- Ed25519 ---- */

static void padd(gf p[4], gf q[4])
{
    gf a, b, c, d, t, e, f, g, h;
    sub(a, p[1], p[0]);
    sub(t, q[1], q[0]);
    mul(a, a, t);
    add(b, p[0], p[1]);
    add(t, q[0], q[1]);
    mul(b, b, t);
    mul(c, p[3], q[3]);
    mul(c, c, D2);
    mul(d, p[2], q[2]);
    add(d, d, d);
    sub(e, b, a);
    sub(f, d, c);
    add(g, d, c);
    add(h, b, a);
    mul(p[0], e, f);
    mul(p[1], h, g);
    mul(p[2], g, f);
    mul(p[3], e, h);
}

static void cswap(gf p[4], gf q[4], int b)
{
    for (int i = 0; i < 4; i++)
        sel(p[i], q[i], b);
}

static void ppack(unsigned char r[32], gf p[4])
{
    gf tx, ty, zi;
    inv(zi, p[2]);
    mul(tx, p[0], zi);
    mul(ty, p[1], zi);
    pack(r, ty);
    r[31] ^= (unsigned char)(parity(tx) << 7);
}

static void scalarmult(gf p[4], gf q[4], const unsigned char s[32])
{
    static const gf zero, one = { 1 };
    set(p[0], zero);
    set(p[1], one);
    set(p[2], one);
    set(p[3], zero);
    for (int i = 255; i >= 0; i--) {
        int b = (s[i / 8] >> (i & 7)) & 1;
        cswap(p, q, b);
        padd(q, p);
        padd(p, p);
        cswap(p, q, b);
    }
}

static void init(void);

static void scalarbase(gf p[4], const unsigned char s[32])
{
    gf q[4];
    init();
    set(q[0], BX);
    set(q[1], BY);
    set(q[2], (gf){ 1 });
    mul(q[3], BX, BY);
    scalarmult(p, q, s);
}

/* The point -P for the encoding P (as the verifier wants it); -1 if none. */
static int unpackneg(gf r[4], const unsigned char p[32])
{
    static const gf zero, one = { 1 };
    gf t, chk, num, den, den2, den4, den6;
    set(r[2], one);
    unpack(r[1], p);
    sqr(num, r[1]);
    mul(den, num, D);
    sub(num, num, r[2]);
    add(den, r[2], den);
    sqr(den2, den);
    sqr(den4, den2);
    mul(den6, den4, den2);
    mul(t, den6, num);
    mul(t, t, den);
    pow2523(t, t);
    mul(t, t, num);
    mul(t, t, den);
    mul(t, t, den);
    mul(r[0], t, den);
    sqr(chk, r[0]);
    mul(chk, chk, den);
    if (neq(chk, num))
        mul(r[0], r[0], I);
    sqr(chk, r[0]);
    mul(chk, chk, den);
    if (neq(chk, num))
        return -1;
    if (parity(r[0]) == (p[31] >> 7))
        sub(r[0], zero, r[0]);
    mul(r[3], r[0], r[1]);
    return 0;
}

/* d = -121665/121666, 2d, sqrt(-1) = 2^((p-1)/4), and the base point
   (y = 4/5, x even). */
static void init(void)
{
    static const gf zero, one = { 1 }, two = { 2 }, four = { 4 }, five = { 5 },
                    k121665 = { 0xdb41, 1 }, k121666 = { 0xdb42, 1 };
    if (ready)
        return;
    gf t;
    inv(t, k121666);
    mul(t, t, k121665);
    sub(D, zero, t);
    add(D2, D, D);
    unsigned char e[32];
    memset(e, 0xff, sizeof(e));
    e[0] = 0xfb;
    e[31] = 0x1f;                       /* (p-1)/4 = 2^253 - 5 */
    power(I, two, e);
    inv(t, five);
    mul(BY, four, t);
    unsigned char y[32];
    pack(y, BY);                        /* sign bit 0 */
    gf p[4];
    unpackneg(p, y);                    /* -B: x odd */
    sub(BX, zero, p[0]);
    (void)one;
    ready = 1;
}

static const int64_t L[32] = { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                               0xa2, 0xde, 0xf9, 0xde, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                               0, 0, 0, 0x10 };

/* r = x mod L (the group order), for x up to 512 bits in 64 signed limbs */
static void modL(unsigned char r[32], int64_t x[64])
{
    int64_t carry;
    int i, j;
    for (i = 63; i >= 32; i--) {
        carry = 0;
        for (j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (j = 0; j < 32; j++)
        x[j] -= carry * L[j];
    for (i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = (unsigned char)(x[i] & 255);
    }
}

static void reduce(unsigned char r[64])
{
    int64_t x[64];
    for (int i = 0; i < 64; i++)
        x[i] = r[i];
    memset(r, 0, 64);
    modL(r, x);
}

static void expand(unsigned char d[64], const unsigned char seed[32])
{
    sha512(seed, 32, d);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;
}

void ed25519_public(unsigned char pk[32], const unsigned char seed[32])
{
    unsigned char d[64];
    gf p[4];
    expand(d, seed);
    scalarbase(p, d);
    ppack(pk, p);
    crypto_wipe(d, sizeof(d));
}

void ed25519_sign(unsigned char sig[64], const void *m, size_t n, const unsigned char seed[32],
                  const unsigned char pk[32])
{
    unsigned char d[64], r[64], h[64];
    int64_t x[64];
    gf p[4];
    struct sha512 s;
    expand(d, seed);
    sha512_init(&s);
    sha512_add(&s, d + 32, 32);
    sha512_add(&s, m, n);
    sha512_done(&s, r);
    reduce(r);
    scalarbase(p, r);
    ppack(sig, p);
    sha512_init(&s);
    sha512_add(&s, sig, 32);
    sha512_add(&s, pk, 32);
    sha512_add(&s, m, n);
    sha512_done(&s, h);
    reduce(h);
    for (int i = 0; i < 64; i++)
        x[i] = i < 32 ? r[i] : 0;
    for (int i = 0; i < 32; i++)
        for (int j = 0; j < 32; j++)
            x[i + j] += h[i] * (int64_t)d[j];
    modL(sig + 32, x);
    crypto_wipe(d, sizeof(d));
    crypto_wipe(r, sizeof(r));
    crypto_wipe(x, sizeof(x));
}

int ed25519_verify(const unsigned char sig[64], const void *m, size_t n,
                   const unsigned char pk[32])
{
    unsigned char h[64], t[32];
    gf p[4], q[4];
    struct sha512 s;
    init();
    /* S must be below L (no malleable signatures) */
    for (int i = 31; i >= 0; i--) {
        if (sig[32 + i] < L[i])
            break;
        if (sig[32 + i] > L[i] || i == 0)
            return -1;
    }
    if (unpackneg(q, pk))
        return -1;
    sha512_init(&s);
    sha512_add(&s, sig, 32);
    sha512_add(&s, pk, 32);
    sha512_add(&s, m, n);
    sha512_done(&s, h);
    reduce(h);
    scalarmult(p, q, h);
    scalarbase(q, sig + 32);
    padd(p, q);
    ppack(t, p);
    return crypto_eq(t, sig, 32) ? 0 : -1;
}
