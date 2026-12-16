#ifndef _CRYPTO_H
#define _CRYPTO_H
/*
 * The cryptography ssh(1) and crypt(3) use (sha2.c, chacha.c, c25519.c):
 * SHA-256 and SHA-512 (FIPS 180-4), ChaCha20 (djb's original layout: a
 * 64-bit nonce and a 64-bit block counter) and Poly1305 (RFC 8439), X25519
 * (RFC 7748) and Ed25519 (RFC 8032). See crypto(3).
 */
#include <stddef.h>
#include <stdint.h>

struct sha256 {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    int n;
};
void sha256_init(struct sha256 *s);
void sha256_add(struct sha256 *s, const void *data, size_t len);
void sha256_done(struct sha256 *s, unsigned char out[32]);
void sha256(const void *data, size_t len, unsigned char out[32]);

struct sha512 {
    uint64_t h[8];
    uint64_t len;
    unsigned char buf[128];
    int n;
};
void sha512_init(struct sha512 *s);
void sha512_add(struct sha512 *s, const void *data, size_t len);
void sha512_done(struct sha512 *s, unsigned char out[64]);
void sha512(const void *data, size_t len, unsigned char out[64]);

/* out = in ^ the keystream from block COUNTER on (out may be in) */
void chacha20_xor(unsigned char *out, const unsigned char *in, size_t n,
                  const unsigned char key[32], const unsigned char nonce[8], uint64_t counter);
void poly1305(unsigned char tag[16], const unsigned char *m, size_t n, const unsigned char key[32]);

void x25519(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32]);
void x25519_base(unsigned char out[32], const unsigned char scalar[32]);

/* A key pair is a 32-byte seed (the private key) and its public key. */
void ed25519_public(unsigned char pk[32], const unsigned char seed[32]);
void ed25519_sign(unsigned char sig[64], const void *m, size_t n, const unsigned char seed[32],
                  const unsigned char pk[32]);
int ed25519_verify(const unsigned char sig[64], const void *m, size_t n,
                   const unsigned char pk[32]);              /* 0: good */

int crypto_eq(const void *a, const void *b, size_t n);      /* 1 if equal; constant time */
void crypto_wipe(void *p, size_t n);                        /* not optimised away */

#endif
