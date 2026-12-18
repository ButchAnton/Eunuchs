#define LOG_SUBSYS SUBSYS_TEST
#include <debug.h>
#include <fmt.h>
#include <kstring.h>
#include <ktest.h>
#include <platform.h>
#include <printk.h>
#include <riscv.h>
#include <sched.h>

extern const struct ktest __ktests_start[], __ktests_end[];

/* The test running now (the watchdog's view), and when it started. */
static const struct ktest *volatile running;
static volatile u64 started;
static u64 timeout_ticks;
static bool timeout_read;

static u64 ms_since(u64 t0) { return (rdtime() - t0) * 1000 / platform.timebase; }

void ktest_watchdog_check(void)
{
    const struct ktest *t = running;
    if (!t || !timeout_ticks || panic_depth || monitor_entry_time)
        return;
    u64 now = rdtime(), t0 = started;
    if (now > t0 && now - t0 > timeout_ticks)
        panic("ktest: %s (%s) has run for %lu s: hung? (ktest.timeout=%lu)", t->name, t->file,
              (unsigned long)((now - t0) / platform.timebase),
              (unsigned long)(timeout_ticks / platform.timebase));
}

void ktest_fail(struct ktest_ctx *kt, const char *file, int line, const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    kt->failures++;
    klog(LOG_ERR, SUBSYS_TEST, "    %s:%d: %s\n", file, line, msg);
}

/* Does NAME start with one of FILTER's comma-separated prefixes? */
static bool ktest_selected(const char *name, const char *filter)
{
    for (const char *p = filter; *p; ) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        if (n && !strncmp(name, p, n))
            return true;
        p += n + (p[n] == ',');
    }
    return false;
}

/*
 * Output is gtest-like and ends with a single "KTEST RESULT: PASS|FAIL" line
 * that scripts can match on. FILTER: prefixes separated by commas (empty:
 * every test).
 */
int ktest_run(const char *filter)
{
    int run = 0, failed = 0;
    size_t flen = filter ? strlen(filter) : 0;

    if (!timeout_read) {
        u64 secs = 30;
        const char *o = cmdline_get("ktest.timeout");
        if (o && *o)
            secs = kstrtoul(o, NULL, 0);
        timeout_ticks = secs * platform.timebase;
        timeout_read = true;
    }
    klog(LOG_INFO, SUBSYS_TEST, "running kernel tests%s%s\n",
         flen ? " matching " : "", flen ? filter : "");

    for (const struct ktest *t = __ktests_start; t < __ktests_end; t++) {
        if (flen && !ktest_selected(t->name, filter))
            continue;
        struct ktest_ctx ctx = { .name = t->name, .failures = 0 };
        klog(LOG_INFO, SUBSYS_TEST, "[ RUN      ] %s\n", t->name);
        softlockup_touch();             /* a new test: the last one's CPU time doesn't count */
        started = rdtime();
        running = t;
        t->fn(&ctx);
        running = NULL;
        u64 ms = ms_since(started);
        run++;
        if (ctx.failures) {
            failed++;
            klog(LOG_ERR, SUBSYS_TEST, "[  FAILED  ] %s (%s, %lu ms)\n", t->name, t->file,
                 (unsigned long)ms);
        } else {
            klog(LOG_INFO, SUBSYS_TEST, "[       OK ] %s (%lu ms)\n", t->name, (unsigned long)ms);
        }
    }

    klog(LOG_INFO, SUBSYS_TEST, "%d tests run, %d passed, %d failed\n", run, run - failed, failed);
    klog(failed ? LOG_ERR : LOG_INFO, SUBSYS_TEST, "KTEST RESULT: %s\n",
         failed || !run ? "FAIL" : "PASS");
    return failed || !run ? (failed ? failed : 1) : 0;
}
