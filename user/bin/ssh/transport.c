/*
 * The SSH transport (RFC 4253): version lines, the binary packet protocol
 * and the key exchange, for both ends.
 *
 * Packets before NEWKEYS are in the clear. After it they use
 * chacha20-poly1305@openssh.com: each direction's 64-byte key is a main
 * key and a header key; with the packet's sequence number as the nonce, the
 * header key encrypts the 4-byte length, the main key's block 0 gives the
 * Poly1305 key and its blocks from 1 on encrypt the rest, and the tag
 * covers the encrypted length and body. Padding makes the body (padding
 * length byte, payload, padding) a multiple of 8 bytes.
 *
 * Key exchange is curve25519-sha256 with an Ed25519 host key, done once at
 * the start: rekeying is not supported. Both ends offer strict key exchange,
 * so the sequence numbers start again from 0 after each NEWKEYS.
 */
#include "ssh.h"
#include <crypto.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VERSION "SSH-2.0-Eunuchs_0.1"

void ssh_init(struct ssh *s, int fd, bool server)
{
    memset(s, 0, sizeof(*s));
    s->fd = fd;
    s->server = server;
}

static void write_all(struct ssh *s, const void *p, size_t n)
{
    const unsigned char *b = p;
    while (n) {
        ssize_t w = write(s->fd, b, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            die("connection lost: %s", w < 0 ? strerror(errno) : "write failed");
        b += w;
        n -= (size_t)w;
    }
}

static void put_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void nonce_of(unsigned char n[8], uint32_t seq)
{
    memset(n, 0, 4);
    put_be32(n + 4, seq);
}

void ssh_send(struct ssh *s, const struct buf *payload)
{
    size_t n = payload->len;
    size_t head = s->keyed_out ? 1 : 5;         /* what counts toward the multiple of 8 */
    size_t pad = 8 - (head + n) % 8;
    if (pad < 4)
        pad += 8;
    size_t len = 1 + n + pad, total = 4 + len + (s->keyed_out ? 16 : 0);
    unsigned char *p = malloc(total);
    if (!p)
        die("out of memory");
    put_be32(p, (uint32_t)len);
    p[4] = (unsigned char)pad;
    memcpy(p + 5, payload->p, n);
    random_bytes(p + 5 + n, pad);
    if (s->keyed_out) {
        unsigned char nonce[8], polykey[32] = { 0 };
        nonce_of(nonce, s->seq_out);
        chacha20_xor(p, p, 4, s->k_out + 32, nonce, 0);
        chacha20_xor(polykey, polykey, 32, s->k_out, nonce, 0);
        chacha20_xor(p + 4, p + 4, len, s->k_out, nonce, 1);
        poly1305(p + 4 + len, p, 4 + len, polykey);
        crypto_wipe(polykey, sizeof(polykey));
    }
    write_all(s, p, total);
    free(p);
    s->seq_out++;
}

int ssh_fill(struct ssh *s)
{
    if (s->in_cap - s->in_len < 16384) {
        size_t cap = s->in_cap ? s->in_cap * 2 : 65536;
        unsigned char *p = realloc(s->in, cap);
        if (!p)
            die("out of memory");
        s->in = p;
        s->in_cap = cap;
    }
    ssize_t r;
    do
        r = read(s->fd, s->in + s->in_len, s->in_cap - s->in_len);
    while (r < 0 && errno == EINTR);
    if (r > 0)
        s->in_len += (size_t)r;
    return r < 0 ? -1 : (int)r;
}

int ssh_next(struct ssh *s, struct buf *payload)
{
    if (s->in_len < 4)
        return 0;
    unsigned char hdr[4], nonce[8];
    memcpy(hdr, s->in, 4);
    if (s->keyed_in) {
        nonce_of(nonce, s->seq_in);
        chacha20_xor(hdr, hdr, 4, s->k_in + 32, nonce, 0);
    }
    uint32_t len = be32(hdr);
    if (len < 5 || len > MAX_PACKET || (s->keyed_in && len % 8))
        die("bad packet length %u", len);
    size_t total = 4 + (size_t)len + (s->keyed_in ? 16 : 0);
    if (s->in_len < total)
        return 0;
    unsigned char *body = s->in + 4;
    if (s->keyed_in) {
        unsigned char polykey[32] = { 0 }, tag[16];
        chacha20_xor(polykey, polykey, 32, s->k_in, nonce, 0);
        poly1305(tag, s->in, 4 + len, polykey);
        crypto_wipe(polykey, sizeof(polykey));
        if (!crypto_eq(tag, s->in + 4 + len, 16))
            die("message authentication failed (corrupted or tampered packet)");
        chacha20_xor(body, body, len, s->k_in, nonce, 1);
    }
    unsigned pad = body[0];
    if (pad + 1 > len)
        die("bad padding");
    buf_clear(payload);
    buf_put(payload, body + 1, len - 1 - pad);
    memmove(s->in, s->in + total, s->in_len - total);
    s->in_len -= total;
    s->seq_in++;
    if (!payload->len)
        die("empty packet");
    return 1;
}

static const char *reason_text(uint32_t r)
{
    static const char *t[] = { "", "host not allowed to connect", "protocol error",
                               "key exchange failed", "reserved", "MAC error", "compression error",
                               "service not available", "protocol version not supported",
                               "host key not verifiable", "connection lost", "by application",
                               "too many connections", "authentication cancelled by user",
                               "no more authentication methods available", "illegal user name" };
    return r < sizeof(t) / sizeof(t[0]) ? t[r] : "unknown reason";
}

void ssh_recv(struct ssh *s, struct buf *payload)
{
    for (;;) {
        int r;
        while (!(r = ssh_next(s, payload)))
            if (ssh_fill(s) <= 0)
                die("connection closed by the other end");
        unsigned type = payload->p[0];
        if (type == MSG_IGNORE || type == MSG_DEBUG || type == MSG_UNIMPLEMENTED)
            continue;
        if (type == MSG_DISCONNECT) {
            struct rd rd = { payload->p + 1, payload->len - 1, false };
            uint32_t code = rd_u32(&rd);
            char *msg = rd_cstr(&rd);
            die("disconnected: %s%s%s", *msg ? msg : reason_text(code), *msg ? "" : "", "");
        }
        return;
    }
}

void ssh_disconnect(struct ssh *s, int reason, const char *msg)
{
    struct buf b = { 0 };
    buf_u8(&b, MSG_DISCONNECT);
    buf_u32(&b, (uint32_t)reason);
    buf_cstr(&b, msg);
    buf_cstr(&b, "");
    ssh_send(s, &b);
    buf_free(&b);
}

/* ---- version lines ---- */

/* One line, byte by byte (so no packet bytes are read along with it). */
static void read_line(struct ssh *s, char *line, size_t cap)
{
    size_t n = 0;
    for (;;) {
        char c;
        ssize_t r = read(s->fd, &c, 1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            die("connection closed during the version exchange");
        if (c == '\n')
            break;
        if (n + 1 < cap)
            line[n++] = c;
    }
    if (n && line[n - 1] == '\r')
        n--;
    line[n] = 0;
}

static void versions(struct ssh *s)
{
    write_all(s, VERSION "\r\n", strlen(VERSION) + 2);
    char *mine = s->server ? s->v_s : s->v_c, *theirs = s->server ? s->v_c : s->v_s;
    strcpy(mine, VERSION);
    for (int i = 0; i < 50; i++) {      /* a server may send other lines first */
        read_line(s, theirs, sizeof(s->v_c));
        if (!strncmp(theirs, "SSH-", 4))
            break;
    }
    if (strncmp(theirs, "SSH-2.0-", 8) && strncmp(theirs, "SSH-1.99-", 9))
        die("the other end does not speak SSH 2 (\"%.60s\")", theirs);
}

/* ---- key exchange ---- */

static bool list_has(const char *list, size_t n, const char *name)
{
    size_t k = strlen(name);
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && list[j] != ',')
            j++;
        if (j - i == k && !memcmp(list + i, name, k))
            return true;
        i = j + 1;
    }
    return false;
}

static void kexinit(struct ssh *s)
{
    struct buf *b = s->server ? &s->i_s : &s->i_c;
    unsigned char cookie[16];
    random_bytes(cookie, sizeof(cookie));
    buf_u8(b, MSG_KEXINIT);
    buf_put(b, cookie, 16);
    buf_cstr(b, s->server ? "curve25519-sha256,curve25519-sha256@libssh.org,kex-strict-s-v00@openssh.com"
                          : "curve25519-sha256,curve25519-sha256@libssh.org,kex-strict-c-v00@openssh.com");
    buf_cstr(b, "ssh-ed25519");
    buf_cstr(b, "chacha20-poly1305@openssh.com");
    buf_cstr(b, "chacha20-poly1305@openssh.com");
    buf_cstr(b, "hmac-sha2-256");      /* (unused with an AEAD cipher) */
    buf_cstr(b, "hmac-sha2-256");
    buf_cstr(b, "none");
    buf_cstr(b, "none");
    buf_cstr(b, "");
    buf_cstr(b, "");
    buf_u8(b, 0);
    buf_u32(b, 0);
    ssh_send(s, b);
}

/* Check the other side's KEXINIT offers what we need. */
static void negotiate(struct ssh *s, const struct buf *peer)
{
    struct rd r = { peer->p + 17, peer->len - 17, false };
    uint32_t n;
    const char *kex = (const char *)rd_str(&r, &n);
    uint32_t nkex = n;
    const char *hk = (const char *)rd_str(&r, &n);
    if (!list_has(kex, nkex, "curve25519-sha256") && !list_has(kex, nkex, "curve25519-sha256@libssh.org"))
        die("no common key exchange method (only curve25519-sha256 is supported)");
    if (!list_has(hk, n, "ssh-ed25519"))
        die("no common host key type (only ssh-ed25519 is supported)");
    for (int i = 0; i < 2; i++) {
        const char *c = (const char *)rd_str(&r, &n);
        if (!list_has(c, n, "chacha20-poly1305@openssh.com"))
            die("no common cipher (only chacha20-poly1305@openssh.com is supported)");
    }
    rd_str(&r, &n);
    rd_str(&r, &n);
    for (int i = 0; i < 2; i++) {
        const char *c = (const char *)rd_str(&r, &n);
        if (!list_has(c, n, "none"))
            die("no common compression (only none is supported)");
    }
    if (r.bad)
        die("bad KEXINIT");
    s->strict = list_has(kex, nkex, s->server ? "kex-strict-c-v00@openssh.com"
                                              : "kex-strict-s-v00@openssh.com");
}

/* H = SHA256(V_C, V_S, I_C, I_S, K_S, Q_C, Q_S, K) */
static void exchange_hash(struct ssh *s, const unsigned char ks_pk[32], const unsigned char qc[32],
                          const unsigned char qs[32], const unsigned char k[32], unsigned char h[32])
{
    struct buf b = { 0 }, blob = { 0 };
    buf_cstr(&b, s->v_c);
    buf_cstr(&b, s->v_s);
    buf_str(&b, s->i_c.p, s->i_c.len);
    buf_str(&b, s->i_s.p, s->i_s.len);
    key_blob(&blob, ks_pk);
    buf_str(&b, blob.p, blob.len);
    buf_free(&blob);
    buf_str(&b, qc, 32);
    buf_str(&b, qs, 32);
    buf_mpint(&b, k, 32);
    sha256(b.p, b.len, h);
    buf_free(&b);
}

/* 64 bytes of key for LETTER: HASH(K || H || letter || session_id), then
   HASH(K || H || K1) (RFC 4253 7.2). */
static void derive(const unsigned char k[32], const unsigned char h[32], char letter,
                   const unsigned char sid[32], unsigned char out[64])
{
    struct buf b = { 0 };
    buf_mpint(&b, k, 32);
    size_t kl = b.len;
    buf_put(&b, h, 32);
    buf_u8(&b, (unsigned char)letter);
    buf_put(&b, sid, 32);
    sha256(b.p, b.len, out);
    b.len = kl;
    buf_put(&b, h, 32);
    buf_put(&b, out, 32);
    sha256(b.p, b.len, out + 32);
    buf_free(&b);
}

static void expect(struct ssh *s, struct buf *p, unsigned type, const char *what)
{
    ssh_recv(s, p);
    if (p->p[0] != type)
        die("expected %s, got message %u", what, p->p[0]);
}

void ssh_handshake(struct ssh *s)
{
    struct buf p = { 0 }, b = { 0 };
    unsigned char priv[32], mine[32], theirs[32], k[32], h[32];
    versions(s);
    kexinit(s);
    expect(s, &p, MSG_KEXINIT, "KEXINIT");
    if (p.len < 17 + 4)
        die("bad KEXINIT");
    buf_put(s->server ? &s->i_c : &s->i_s, p.p, p.len);
    negotiate(s, &p);

    random_bytes(priv, sizeof(priv));
    x25519_base(mine, priv);
    if (s->server) {
        expect(s, &p, MSG_KEX_ECDH_INIT, "KEX_ECDH_INIT");
        struct rd r = { p.p + 1, p.len - 1, false };
        uint32_t n;
        const unsigned char *q = rd_str(&r, &n);
        if (r.bad || n != 32)
            die("bad KEX_ECDH_INIT");
        memcpy(theirs, q, 32);
        x25519(k, priv, theirs);
        exchange_hash(s, s->hostkey->pk, theirs, mine, k, h);
        unsigned char sig[64];
        ed25519_sign(sig, h, 32, s->hostkey->seed, s->hostkey->pk);
        buf_u8(&b, MSG_KEX_ECDH_REPLY);
        struct buf blob = { 0 };
        key_blob(&blob, s->hostkey->pk);
        buf_str(&b, blob.p, blob.len);
        buf_clear(&blob);
        buf_str(&b, mine, 32);
        buf_cstr(&blob, "ssh-ed25519");
        buf_str(&blob, sig, 64);
        buf_str(&b, blob.p, blob.len);
        buf_free(&blob);
        ssh_send(s, &b);
    } else {
        buf_u8(&b, MSG_KEX_ECDH_INIT);
        buf_str(&b, mine, 32);
        ssh_send(s, &b);
        expect(s, &p, MSG_KEX_ECDH_REPLY, "KEX_ECDH_REPLY");
        struct rd r = { p.p + 1, p.len - 1, false };
        uint32_t n, sn;
        const unsigned char *blob = rd_str(&r, &n);
        if (!blob_key(blob, n, s->server_pk))
            die("the server's host key is not an Ed25519 key");
        const unsigned char *q = rd_str(&r, &n);
        const unsigned char *sigblob = rd_str(&r, &sn);
        if (r.bad || n != 32)
            die("bad KEX_ECDH_REPLY");
        memcpy(theirs, q, 32);
        struct rd sr = { sigblob, sn, false };
        if (!rd_streq(&sr, "ssh-ed25519"))
            die("bad host key signature type");
        const unsigned char *sig = rd_str(&sr, &n);
        if (sr.bad || n != 64)
            die("bad host key signature");
        x25519(k, priv, theirs);
        exchange_hash(s, s->server_pk, mine, theirs, k, h);
        if (ed25519_verify(sig, h, 32, s->server_pk))
            die("the server's host key signature is wrong");
    }
    static const unsigned char zero[32];
    if (crypto_eq(k, zero, 32))
        die("key exchange produced a zero secret");
    memcpy(s->session_id, h, 32);
    derive(k, h, s->server ? 'D' : 'C', s->session_id, s->k_out);
    derive(k, h, s->server ? 'C' : 'D', s->session_id, s->k_in);
    crypto_wipe(priv, sizeof(priv));
    crypto_wipe(k, sizeof(k));

    buf_clear(&b);
    buf_u8(&b, MSG_NEWKEYS);
    ssh_send(s, &b);
    s->keyed_out = true;
    if (s->strict)
        s->seq_out = 0;
    expect(s, &p, MSG_NEWKEYS, "NEWKEYS");
    s->keyed_in = true;
    if (s->strict)
        s->seq_in = 0;
    buf_free(&p);
    buf_free(&b);
}
