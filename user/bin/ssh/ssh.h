/*
 * ssh, sshd and ssh-keygen: SSH 2 (RFC 4251-4254) with one set of
 * algorithms, OpenSSH's modern defaults:
 *
 *   key exchange  curve25519-sha256 (RFC 8731), with strict key exchange
 *                 (kex-strict-*-v00@openssh.com, against the Terrapin attack)
 *   host keys     ssh-ed25519 (RFC 8709)
 *   cipher        chacha20-poly1305@openssh.com (OpenSSH's PROTOCOL.chacha20poly1305)
 *   compression   none
 *
 * buf.c: buffers, base64 and key files; transport.c: the version exchange,
 * packets and key exchange; sshd.c, client.c, keygen.c: the programs;
 * main.c picks one by the name it was run as.
 */
#ifndef SSH_H
#define SSH_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MSG_DISCONNECT = 1, MSG_IGNORE = 2, MSG_UNIMPLEMENTED = 3, MSG_DEBUG = 4,
    MSG_SERVICE_REQUEST = 5, MSG_SERVICE_ACCEPT = 6, MSG_EXT_INFO = 7,
    MSG_KEXINIT = 20, MSG_NEWKEYS = 21, MSG_KEX_ECDH_INIT = 30, MSG_KEX_ECDH_REPLY = 31,
    MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE = 51, MSG_USERAUTH_SUCCESS = 52,
    MSG_USERAUTH_BANNER = 53, MSG_USERAUTH_PK_OK = 60,
    MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_SUCCESS = 81, MSG_REQUEST_FAILURE = 82,
    MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION = 91, MSG_CHANNEL_OPEN_FAILURE = 92,
    MSG_CHANNEL_WINDOW_ADJUST = 93, MSG_CHANNEL_DATA = 94, MSG_CHANNEL_EXTENDED_DATA = 95,
    MSG_CHANNEL_EOF = 96, MSG_CHANNEL_CLOSE = 97, MSG_CHANNEL_REQUEST = 98,
    MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100,
};

#define MAX_PACKET 35000                /* the most we accept (RFC 4253 6.1) */
#define MAX_DATA   32768                /* channel data per packet */

/* ---- buf.c ---- */

/* A growing byte buffer for building messages. */
struct buf {
    unsigned char *p;
    size_t len, cap;
};
void buf_put(struct buf *b, const void *data, size_t n);
void buf_u8(struct buf *b, unsigned v);
void buf_u32(struct buf *b, uint32_t v);
void buf_str(struct buf *b, const void *data, size_t n);     /* uint32 length, bytes */
void buf_cstr(struct buf *b, const char *s);
void buf_mpint(struct buf *b, const unsigned char *be, size_t n);  /* unsigned, big-endian */
void buf_clear(struct buf *b);
void buf_free(struct buf *b);

/* Reading a message: each getter returns 0 (and sets bad) past the end. */
struct rd {
    const unsigned char *p;
    size_t n;
    bool bad;
};
unsigned rd_u8(struct rd *r);
uint32_t rd_u32(struct rd *r);
const unsigned char *rd_str(struct rd *r, uint32_t *len);
char *rd_cstr(struct rd *r);            /* a malloc'd copy, NUL-terminated */
bool rd_streq(struct rd *r, const char *s);

char *b64_encode(const unsigned char *p, size_t n, bool pad);   /* malloc'd */
long b64_decode(unsigned char *out, size_t cap, const char *s, size_t n);

void random_bytes(void *p, size_t n);
void die(const char *fmt, ...);
extern const char *progname;

/* Ed25519 keys: the 32-byte seed is the private key. */
struct key {
    unsigned char seed[32], pk[32];
    char comment[128];
};
void key_blob(struct buf *b, const unsigned char pk[32]);   /* string "ssh-ed25519", string pk */
bool blob_key(const unsigned char *blob, size_t n, unsigned char pk[32]);
char *key_fingerprint(const unsigned char pk[32]);          /* "SHA256:..." (malloc'd) */
char *key_public_line(const unsigned char pk[32], const char *comment);    /* malloc'd */
bool parse_public_line(const char *line, unsigned char pk[32]);
int key_load(const char *path, struct key *k, char *err, size_t errlen);   /* 0 ok */
int key_save(const char *path, const struct key *k);        /* private (0600) and .pub */

/* ---- transport.c ---- */

struct ssh {
    int fd;
    bool server, strict, keyed_in, keyed_out;
    char v_c[256], v_s[256];            /* the version lines, without CR LF */
    struct buf i_c, i_s;                /* the KEXINIT payloads */
    unsigned char session_id[32];
    unsigned char k_in[64], k_out[64];  /* chacha20-poly1305: main key, then header key */
    uint32_t seq_in, seq_out;
    unsigned char *in;                  /* bytes read but not yet a packet */
    size_t in_len, in_cap;
    const struct key *hostkey;          /* the server's */
    unsigned char server_pk[32];        /* the client: the server's host key */
};
void ssh_init(struct ssh *s, int fd, bool server);
void ssh_send(struct ssh *s, const struct buf *payload);
int ssh_fill(struct ssh *s);            /* read what is there: >0, 0 at end, -1 error */
int ssh_next(struct ssh *s, struct buf *payload);   /* 1: a packet; 0: need more */
void ssh_recv(struct ssh *s, struct buf *payload);  /* blocking; skips IGNORE and DEBUG */
void ssh_disconnect(struct ssh *s, int reason, const char *msg);
void ssh_handshake(struct ssh *s);      /* versions, key exchange, NEWKEYS */

#endif
