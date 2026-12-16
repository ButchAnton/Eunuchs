/*
 * Random numbers: a ChaCha20 generator with fast key erasure.
 *
 * The state is a 256-bit key. Output is ChaCha20's keystream under that key
 * (a fresh counter each time), and after every request one more block
 * becomes the new key, so what was handed out can't be recomputed from a
 * later state. Entropy goes into a 32-byte pool (random_add: xor, rotating);
 * the next request folds the pool into the key through one ChaCha20 block
 * keyed by key ^ pool.
 *
 * Seeds: at boot, the low bits of rdtime around short busy loops (jitter,
 * random_init); 64 bytes from QEMU's virtio-rng device if there is one
 * (-device virtio-rng-device, which make run attaches; virtio_rng.c);
 * and the time of every interrupt (random_irq, mixed in lock-free and
 * folded in with the pool). There is no blocking and no entropy estimate:
 * /dev/random and /dev/urandom are the same, like Linux since 5.6.
 */
#define LOG_SUBSYS SUBSYS_DRV
#include <fs.h>
#include <kstring.h>
#include <printk.h>
#include <proc.h>
#include <random.h>
#include <riscv.h>
#include <sched.h>
#include <spinlock.h>
#include <uapi/errno.h>

static spinlock_t lock = SPINLOCK_INIT("random");
static u32 key[8];
static u8 pool[32];
static unsigned pool_pos;
static bool pool_dirty;
static u64 counter;
static volatile u64 irq_mix[8];
static volatile unsigned irq_pos;
static u64 bytes_out, bytes_in, reads;

#define ROTL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))
#define QR(a, b, c, d)                                   \
    a += b, d ^= a, d = ROTL(d, 16), c += d, b ^= c, b = ROTL(b, 12), \
    a += b, d ^= a, d = ROTL(d, 8), c += d, b ^= c, b = ROTL(b, 7)

static void chacha_block(const u32 k[8], u64 ctr, u32 out[16])
{
    u32 s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, k[0], k[1], k[2], k[3],
                  k[4], k[5], k[6], k[7], (u32)ctr, (u32)(ctr >> 32), 0, 0 };
    u32 x[16];
    memcpy(x, s, sizeof(x));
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
        out[i] = x[i] + s[i];
}

static void add_locked(const void *buf, size_t n)
{
    const u8 *b = buf;
    for (size_t i = 0; i < n; i++) {
        u8 *p = &pool[pool_pos++ % sizeof(pool)];
        *p = (u8)(((*p << 3) | (*p >> 5)) ^ b[i]);
    }
    pool_dirty = true;
}

void random_add(const void *buf, size_t n)
{
    unsigned long flags = spin_lock_irqsave(&lock);
    add_locked(buf, n);
    bytes_in += n;
    spin_unlock_irqrestore(&lock, flags);
}

void random_irq(u64 v)
{
    unsigned i = irq_pos++ & 7;
    irq_mix[i] = (irq_mix[i] << 7 | irq_mix[i] >> 57) ^ (v * 0x9e3779b97f4a7c15ULL);
}

/* Fold the pool and the interrupt timings into the key (under the lock). */
static void reseed_locked(void)
{
    u64 m[8];
    for (int i = 0; i < 8; i++)
        m[i] = irq_mix[i];
    add_locked(m, sizeof(m));
    u32 k[8], out[16];
    for (int i = 0; i < 8; i++) {
        u32 w = (u32)pool[4 * i] | (u32)pool[4 * i + 1] << 8 | (u32)pool[4 * i + 2] << 16 |
                (u32)pool[4 * i + 3] << 24;
        k[i] = key[i] ^ w;
    }
    chacha_block(k, ~0ULL, out);
    memcpy(key, out, sizeof(key));
    memset(pool, 0, sizeof(pool));
    memset(out, 0, sizeof(out));
    pool_dirty = false;
}

void random_get(void *buf, size_t n)
{
    u8 *b = buf;
    unsigned long flags = spin_lock_irqsave(&lock);
    reseed_locked();
    u32 out[16];
    while (n) {
        chacha_block(key, counter++, out);
        size_t c = MIN(n, sizeof(out));
        memcpy(b, out, c);
        b += c;
        n -= c;
        bytes_out += c;
    }
    chacha_block(key, counter++, out);      /* fast key erasure */
    memcpy(key, out, sizeof(key));
    memset(out, 0, sizeof(out));
    reads++;
    spin_unlock_irqrestore(&lock, flags);
}

/* Timer jitter: how long short loops take varies with caches, the host
   and QEMU's scheduling; keep the low bits of many samples. */
void random_init(void)
{
    u64 samples[64];
    volatile u64 sink = 0;
    for (int i = 0; i < 64; i++) {
        u64 t0 = rdtime();
        for (int j = 0; j < 50 + (int)(t0 & 63); j++)
            sink += j * t0;
        samples[i] = rdtime() - t0 + (t0 << 20);
    }
    random_add(samples, sizeof(samples));
    (void)sink;
}

void random_print(int (*print)(const char *fmt, ...))
{
    print("random: %lu reads, %lu bytes out, %lu bytes mixed in\n", (unsigned long)reads,
          (unsigned long)bytes_out, (unsigned long)bytes_in);
}

/* ---- /dev/random, /dev/urandom ---- */

static long random_rd(struct file *f, void *buf, size_t n, bool user)
{
    (void)f;
    u8 tmp[256];
    size_t done = 0;
    while (done < n) {
        size_t c = MIN(n - done, sizeof(tmp));
        random_get(tmp, c);
        if (user ? copy_to_user((uintptr_t)buf + done, tmp, c) : (memcpy((u8 *)buf + done, tmp, c), 0))
            return done ? (long)done : -EFAULT;
        done += c;
        if (done < n && thread_signal_pending(current))
            break;
    }
    memset(tmp, 0, sizeof(tmp));
    return done;
}

/* Anyone may write: it is mixed in (and can't make the output worse). */
static long random_wr(struct file *f, const void *buf, size_t n, bool user)
{
    (void)f;
    u8 tmp[256];
    size_t done = 0;
    while (done < n) {
        size_t c = MIN(n - done, sizeof(tmp));
        if (user ? copy_from_user(tmp, (uintptr_t)buf + done, c) : (memcpy(tmp, (const u8 *)buf + done, c), 0))
            return done ? (long)done : -EFAULT;
        random_add(tmp, c);
        done += c;
    }
    return n;
}

const struct chr_ops random_ops = { .read = random_rd, .write = random_wr };

/* getrandom(buf, len, flags): never blocks, so the flags change nothing. */
long do_getrandom(const u64 *a)
{
    uintptr_t buf = a[0];
    size_t n = a[1];
    if (a[2] & ~7ULL)
        return -EINVAL;
    u8 tmp[256];
    size_t done = 0;
    while (done < n) {
        size_t c = MIN(n - done, sizeof(tmp));
        random_get(tmp, c);
        if (copy_to_user(buf + done, tmp, c))
            return done ? (long)done : -EFAULT;
        done += c;
    }
    memset(tmp, 0, sizeof(tmp));
    return done;
}
