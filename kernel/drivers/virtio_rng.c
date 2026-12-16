/*
 * virtio entropy device (QEMU's -device virtio-rng-device): one queue of
 * buffers the device fills with random bytes from the host. At boot we
 * post one 64-byte buffer; the interrupt mixes it into the kernel's
 * generator (core/random.c). More is never asked for: the generator
 * stretches the seed, and interrupt timing keeps adding to it.
 */
#define LOG_SUBSYS SUBSYS_DRV
#include <irq.h>
#include <kstring.h>
#include <mm.h>
#include <printk.h>
#include <random.h>
#include <virtio.h>

static struct virtio_dev dev;
static struct virtqueue vq;
static u8 *seed;

static void rng_irq(void *arg)
{
    (void)arg;
    virtio_ack_irq(&dev);
    u32 len;
    if (virtq_get(&vq, &len) && seed) {
        random_add(seed, len);
        memset(seed, 0, 64);
        pr_info("random: %u bytes from virtio-rng\n", len);
    }
}

int rng_init(void)
{
    if (virtio_find(VIRTIO_DEV_RNG, 0, &dev))
        return 0;
    if (virtq_init(&dev, &vq, 0, 8)) {
        pr_err("virtio-rng: cannot set up the queue\n");
        return 0;
    }
    seed = kzalloc(64);
    if (!seed)
        return 0;
    irq_register(dev.irq, "virtio-rng", rng_irq, NULL);
    virtio_ready(&dev);
    struct virtio_buf b = { dma_addr(seed), 64, true };
    virtq_add(&vq, &b, 1, seed);
    virtq_kick(&dev, &vq);
    return 1;
}
