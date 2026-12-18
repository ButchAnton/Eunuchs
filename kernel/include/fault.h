#ifndef EUNUCHS_FAULT_H
#define EUNUCHS_FAULT_H

/*
 * Fault injection (debug/fault.c): make kernel calls fail at random, to
 * exercise error paths that normal runs never reach. Each point fails the
 * given percentage of its calls, but only for user processes that asked for
 * it (/proc/fault "self", the fault(8) command), or for every user process
 * but init when a boot option set a percentage. Kernel threads, init and
 * interrupt handlers never see injected failures.
 *
 *   kmalloc.fail=<percent>   kmalloc, kzalloc and the slab caches return NULL
 *   page.fail=<percent>      page allocations return NULL
 *   blk.fail=<percent>       disk reads, writes and flushes return -EIO
 *   blkw.fail=<percent>      disk writes and flushes only (reads succeed)
 */

#include <types.h>

enum fault_point { FAULT_KMALLOC, FAULT_PAGE, FAULT_BLK, FAULT_BLKW, FAULT_NPOINTS };

void fault_init(void);
bool fault_should_fail(enum fault_point p);
void fault_print(int (*print)(const char *fmt, ...));
long fault_write(const char *buf, size_t n);    /* /proc/fault */
/* Tests: set a percentage that also applies to kernel thread t (NULL: none);
   returns the old percentage. */
struct thread;
u32 fault_set_testing(enum fault_point p, u32 percent, struct thread *t);

#endif
