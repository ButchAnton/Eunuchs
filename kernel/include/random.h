#ifndef RANDOM_H
#define RANDOM_H
#include <types.h>

/* The kernel's random numbers (core/random.c): a ChaCha20 generator seeded
   from virtio-rng, timer jitter and interrupt timing. */
void random_init(void);                         /* timer jitter; at boot */
void random_add(const void *buf, size_t n);     /* mix bytes in (any context) */
void random_irq(u64 v);                         /* an interrupt's timing; lock-free */
void random_get(void *buf, size_t n);           /* never blocks */
int rng_init(void);                             /* drivers/virtio_rng.c: 1 if a device */
void random_print(int (*print)(const char *fmt, ...));
extern const struct chr_ops random_ops;         /* /dev/random, /dev/urandom */

#endif
