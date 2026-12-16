/*
 * ChaCha20 and Poly1305 (RFC 8439), for ssh's chacha20-poly1305@openssh.com.
 *
 * chacha20_xor uses djb's original layout: words 12 and 13 are a 64-bit
 * block counter and words 14 and 15 a 64-bit nonce, as OpenSSH does (the
 * RFC's 32-bit counter and 96-bit nonce are the same words split
 * differently). Poly1305 keeps the accumulator in five 26-bit limbs, so it
 * needs only 32x32->64-bit multiplies.
 */
#include <crypto.h>
#include <string.h>

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

#define ROTL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))
#define QR(a, b, c, d)                                                    \
    a += b, d ^= a, d = ROTL(d, 16), c += d, b ^= c, b = ROTL(b, 12),    \
    a += b, d ^= a, d = ROTL(d, 8), c += d, b ^= c, b = ROTL(b, 7)

static void block(const uint32_t in[16], unsigned char out[64])
{
    uint32_t x[16];
    memcpy(x, in, sizeof(x));
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);
        QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);
        QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++)
        put_le32(out + 4 * i, x[i] + in[i]);
}

void chacha20_xor(unsigned char *out, const unsigned char *in, size_t n,
                  const unsigned char key[32], const unsigned char nonce[8], uint64_t counter)
{
    uint32_t s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };
    for (int i = 0; i < 8; i++)
        s[4 + i] = le32(key + 4 * i);
    s[14] = le32(nonce);
    s[15] = le32(nonce + 4);
    unsigned char ks[64];
    while (n) {
        s[12] = (uint32_t)counter;
        s[13] = (uint32_t)(counter >> 32);
        block(s, ks);
        size_t c = n < 64 ? n : 64;
        for (size_t i = 0; i < c; i++)
            out[i] = in[i] ^ ks[i];
        out += c;
        in += c;
        n -= c;
        counter++;
    }
    crypto_wipe(ks, sizeof(ks));
    crypto_wipe(s, sizeof(s));
}

void poly1305(unsigned char tag[16], const unsigned char *m, size_t n, const unsigned char key[32])
{
    const uint32_t M26 = 0x3ffffff;
    uint32_t r0 = le32(key) & 0x3ffffff, r1 = (le32(key + 3) >> 2) & 0x3ffff03,
             r2 = (le32(key + 6) >> 4) & 0x3ffc0ff, r3 = (le32(key + 9) >> 6) & 0x3f03fff,
             r4 = (le32(key + 12) >> 8) & 0x00fffff;
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0, c;
    unsigned char last[16];

    while (n) {
        const unsigned char *b = m;
        uint32_t hibit = 1u << 24;
        size_t k = n < 16 ? n : 16;
        if (k < 16) {                   /* the last partial block: a 1 byte, then zeros */
            memset(last, 0, sizeof(last));
            memcpy(last, m, k);
            last[k] = 1;
            b = last;
            hibit = 0;
        }
        h0 += le32(b) & M26;
        h1 += (le32(b + 3) >> 2) & M26;
        h2 += (le32(b + 6) >> 4) & M26;
        h3 += (le32(b + 9) >> 6) & M26;
        h4 += (le32(b + 12) >> 8) | hibit;
        uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
        uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
        uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
        uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
        uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;
        c = (uint32_t)(d0 >> 26), h0 = (uint32_t)d0 & M26, d1 += c;
        c = (uint32_t)(d1 >> 26), h1 = (uint32_t)d1 & M26, d2 += c;
        c = (uint32_t)(d2 >> 26), h2 = (uint32_t)d2 & M26, d3 += c;
        c = (uint32_t)(d3 >> 26), h3 = (uint32_t)d3 & M26, d4 += c;
        c = (uint32_t)(d4 >> 26), h4 = (uint32_t)d4 & M26, h0 += c * 5;
        c = h0 >> 26, h0 &= M26, h1 += c;
        m += k;
        n -= k;
    }

    /* fully carry h, then h - p if h >= p */
    c = h1 >> 26, h1 &= M26, h2 += c;
    c = h2 >> 26, h2 &= M26, h3 += c;
    c = h3 >> 26, h3 &= M26, h4 += c;
    c = h4 >> 26, h4 &= M26, h0 += c * 5;
    c = h0 >> 26, h0 &= M26, h1 += c;
    uint32_t g0 = h0 + 5;
    c = g0 >> 26, g0 &= M26;
    uint32_t g1 = h1 + c;
    c = g1 >> 26, g1 &= M26;
    uint32_t g2 = h2 + c;
    c = g2 >> 26, g2 &= M26;
    uint32_t g3 = h3 + c;
    c = g3 >> 26, g3 &= M26;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1;     /* all ones if h >= p */
    h0 = (h0 & ~mask) | (g0 & mask);
    h1 = (h1 & ~mask) | (g1 & mask);
    h2 = (h2 & ~mask) | (g2 & mask);
    h3 = (h3 & ~mask) | (g3 & mask);
    h4 = (h4 & ~mask) | (g4 & mask);

    /* h mod 2^128, plus s */
    uint32_t w0 = h0 | h1 << 26, w1 = h1 >> 6 | h2 << 20, w2 = h2 >> 12 | h3 << 14,
             w3 = h3 >> 18 | h4 << 8;
    uint64_t f = (uint64_t)w0 + le32(key + 16);
    put_le32(tag, (uint32_t)f);
    f = (uint64_t)w1 + le32(key + 20) + (f >> 32);
    put_le32(tag + 4, (uint32_t)f);
    f = (uint64_t)w2 + le32(key + 24) + (f >> 32);
    put_le32(tag + 8, (uint32_t)f);
    f = (uint64_t)w3 + le32(key + 28) + (f >> 32);
    put_le32(tag + 12, (uint32_t)f);
}
