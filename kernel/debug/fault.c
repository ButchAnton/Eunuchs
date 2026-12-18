/*
 * Fault injection: see include/fault.h. The checks are cheap when nothing is
 * enabled (one load), so the points stay compiled in.
 */
#define LOG_SUBSYS SUBSYS_DEBUG
#include <debug.h>
#include <fault.h>
#include <fmt.h>
#include <kstring.h>
#include <percpu.h>
#include <printk.h>
#include <proc.h>
#include <riscv.h>
#include <sched.h>
#include <trace.h>
#include <uapi/errno.h>

static struct {
    const char *name;
    u32 percent;
    u64 calls, injected;            /* calls that could have failed, and did */
} points[FAULT_NPOINTS] = {
    [FAULT_KMALLOC] = { "kmalloc" },
    [FAULT_PAGE] = { "page" },
    [FAULT_BLK] = { "blk" },
    [FAULT_BLKW] = { "blkw" },
};
static bool any;                    /* some percentage is set */
static bool every_proc;              /* every user process but init, not just marked ones */
static struct thread *testing;       /* this kernel thread too (ktest) */
static u64 seed = 0x9e3779b97f4a7c15ULL;

static void update_any(void)
{
    bool a = false;
    for (int i = 0; i < FAULT_NPOINTS; i++)
        a |= points[i].percent != 0;
    any = a;
}

/* xorshift64*: cheap, lock-free (a lost update just repeats a number). */
static u32 next_random(void)
{
    u64 x = __atomic_load_n(&seed, __ATOMIC_RELAXED);
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    __atomic_store_n(&seed, x, __ATOMIC_RELAXED);
    return (u32)((x * 0x2545f4914f6cdd1dULL) >> 32);
}

void fault_init(void)
{
    static const char *const opts[FAULT_NPOINTS] = { "kmalloc.fail", "page.fail", "blk.fail",
                                                      "blkw.fail" };
    seed ^= rdtime();
    for (int i = 0; i < FAULT_NPOINTS; i++) {
        const char *v = cmdline_get(opts[i]);
        if (!v || !*v)
            continue;
        points[i].percent = MIN(kstrtoul(v, NULL, 10), 100UL);
        if (points[i].percent) {
            every_proc = true;
            pr_warn("%s=%u: failing %u%% of %s calls of user processes on purpose\n", opts[i],
                    points[i].percent, points[i].percent, points[i].name);
        }
    }
    update_any();
}

bool fault_should_fail(enum fault_point p)
{
    if (likely(!any) || !points[p].percent || in_interrupt())
        return false;
    struct thread *t = current;
    if (!t || !t->proc) {
        if (!t || t != testing)
            return false;
    } else if (!(every_proc ? t->proc->pid > 1 : t->proc->fault_inject)) {
        return false;
    }
    STAT_ADD(points[p].calls, 1);
    if (next_random() % 100 >= points[p].percent)
        return false;
    STAT_ADD(points[p].injected, 1);
    trace(mark, (uintptr_t)points[p].name, p, 0);
    return true;
}

u32 fault_set_testing(enum fault_point p, u32 percent, struct thread *t)
{
    u32 old = points[p].percent;
    points[p].percent = percent;
    testing = t;
    update_any();
    return old;
}

void fault_print(int (*print)(const char *fmt, ...))
{
    u64 total = 0;
    print("%-8s %7s %10s %10s\n", "point", "percent", "calls", "failed");
    for (int i = 0; i < FAULT_NPOINTS; i++) {
        print("%-8s %6u%% %10lu %10lu\n", points[i].name, points[i].percent,
              (unsigned long)points[i].calls, (unsigned long)points[i].injected);
        total += points[i].injected;
    }
    print("scope: %s\n", every_proc ? "every user process but init"
                                   : "processes that wrote \"self\" here, and their children");
    print("injected %lu\n", (unsigned long)total);
}

/*
 * Writes (root): words separated by spaces or newlines.
 *   kmalloc N | page N | blk N | blkw N   set a percentage (0-100)
 *   self                         the writing process (and its future children) may fail
 *   all                          every user process but init may fail
 *   off                          all percentages 0, scope back to marked processes
 */
long fault_write(const char *buf, size_t n)
{
    const char *s = buf;
    for (;;) {
        while (*s == ' ' || *s == '\n' || *s == '\t')
            s++;
        if (!*s)
            break;
        const char *w = s;
        while (*s && *s != ' ' && *s != '\n' && *s != '\t')
            s++;
        size_t len = (size_t)(s - w);
        int pt = -1;
        for (int i = 0; i < FAULT_NPOINTS; i++)
            if (len == strlen(points[i].name) && !strncmp(w, points[i].name, len))
                pt = i;
        if (pt >= 0) {
            while (*s == ' ' || *s == '\t')
                s++;
            if (*s < '0' || *s > '9')
                return -EINVAL;
            const char *end;
            unsigned long v = kstrtoul(s, &end, 10);
            if (v > 100)
                return -EINVAL;
            points[pt].percent = (u32)v;
            s = end;
        } else if (len == 4 && !strncmp(w, "self", 4)) {
            struct proc *p = current_proc();
            if (!p)
                return -EINVAL;
            p->fault_inject = true;
        } else if (len == 3 && !strncmp(w, "all", 3)) {
            every_proc = true;
        } else if (len == 3 && !strncmp(w, "off", 3)) {
            for (int i = 0; i < FAULT_NPOINTS; i++)
                points[i].percent = 0;
            every_proc = false;
        } else {
            return -EINVAL;
        }
    }
    update_any();
    pr_info("fault injection: kmalloc %u%%, page %u%%, blk %u%%, blkw %u%% (%s)\n",
            points[FAULT_KMALLOC].percent, points[FAULT_PAGE].percent, points[FAULT_BLK].percent,
            points[FAULT_BLKW].percent,
            every_proc ? "every user process" : "marked processes");
    return (long)n;
}
