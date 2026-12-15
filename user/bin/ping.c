/*
 * ping [-c count] [-i interval] [-s size] [-W timeout] host
 * ICMP echo through a raw socket (root only). host: a.b.c.d, localhost,
 * or "host"/"gateway" for the QEMU host (10.0.2.2).
 *
 * As on Linux: without -c it pings until interrupted; the interval (between
 * one request and the next, default 1) and the timeout (how long to wait
 * after the last request for the replies still due, default 1) are seconds,
 * with a fraction if wanted. Replies are matched to the requests sent: a
 * second reply to one request is marked DUP! and counted apart. An
 * interrupt (^C) ends it with the statistics.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct icmp {
    uint8_t type, code;
    uint16_t sum, id, seq;
    uint64_t sent_us;
    uint8_t data[1400];
};

static uint8_t answered[65536 / 8];         /* by sequence number */
static volatile int interrupted;

static void on_int(int sig)
{
    (void)sig;
    interrupted = 1;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(1, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static uint16_t cksum(const void *p, int len)
{
    const uint8_t *b = p;
    uint32_t sum = 0;
    for (int i = 0; i + 1 < len; i += 2)
        sum += (uint32_t)(b[i] << 8 | b[i + 1]);
    if (len & 1)
        sum += (uint32_t)b[len - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return htons((uint16_t)~sum);
}

static int usage(void)
{
    eprintf("usage: ping [-c count] [-i seconds] [-s size] [-W seconds] host\n");
    return 2;
}

/* A whole number >= lo, or -1. */
static long whole(const char *s, long lo)
{
    char *end;
    long v = strtol(s, &end, 10);
    return end == s || *end || v < lo ? -1 : v;
}

/* Seconds (a fraction allowed, at least 1 ms) as microseconds, or 0. */
static uint64_t seconds(const char *s)
{
    char *end;
    double v = strtod(s, &end);
    return end == s || *end || v < 0.001 || v > 86400 ? 0 : (uint64_t)(v * 1e6 + 0.5);
}

int main(int argc, char **argv)
{
    long count = 0, size = 56;              /* count 0: until interrupted */
    uint64_t interval = 1000000, wait_us = 1000000;
    const char *host = NULL;
    for (int i = 1; i < argc; i++) {
        const char *o = argv[i];
        if (o[0] != '-' || !o[1]) {
            if (host)
                return usage();
            host = o;
            continue;
        }
        if (strlen(o) != 2 || !strchr("ciWs", o[1]) || i + 1 >= argc)
            return usage();
        const char *v = argv[++i];
        int bad = 0;
        switch (o[1]) {
        case 'c': bad = (count = whole(v, 1)) < 0; break;
        case 's': bad = (size = whole(v, 0)) < 0; break;
        case 'i': bad = !(interval = seconds(v)); break;
        case 'W': bad = !(wait_us = seconds(v)); break;
        }
        if (bad) {
            eprintf("ping: bad value for %s: %s\n", o, v);
            return 2;
        }
    }
    struct in_addr dst;
    if (!host)
        return usage();
    if (resolve_host(host, &dst)) {
        eprintf("ping: unknown host %s\n", host);
        return 2;
    }
    if (size < 8)
        size = 8;
    if (size > 1400)
        size = 1400;
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (fd < 0) {
        eprintf("ping: socket: %s\n", strerror(errno));
        return 2;
    }
    signal(SIGINT, on_int);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr = dst };
    uint16_t id = (uint16_t)getpid();
    char ip[16];
    strcpy(ip, inet_ntoa(dst));
    printf("PING %s (%s): %ld data bytes\n", host, ip, size);
    fflush(stdout);

    long sent = 0, received = 0, dups = 0, seq = 0;
    uint64_t min = ~0ULL, max = 0, total = 0, start = now_us(), next = start, last = start;
    while (!interrupted) {
        uint64_t t = now_us();
        int more = count == 0 || seq < count;
        if (more && t >= next) {
            struct icmp m;
            memset(&m, 0, sizeof(m));
            seq++;
            uint16_t s16 = (uint16_t)seq;
            answered[s16 / 8] &= (uint8_t)~(1 << (s16 % 8));
            m.type = 8;
            m.id = htons(id);
            m.seq = htons(s16);
            m.sent_us = t;
            for (int k = 0; k < size - 8; k++)
                m.data[k] = (uint8_t)k;
            int len = 8 + (int)size;
            m.sum = cksum(&m, len);
            if (sendto(fd, &m, (size_t)len, 0, (struct sockaddr *)&to, sizeof(to)) < 0)
                eprintf("ping: sendto: %s\n", strerror(errno));
            else
                sent++;
            last = t;
            next = t + interval;            /* from this request, not its reply */
            continue;
        }
        uint64_t until;
        if (more)
            until = next;
        else if (received >= sent || t >= last + wait_us)
            break;                          /* every reply in, or no more coming */
        else
            until = last + wait_us;
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, (int)((until - t + 999) / 1000)) <= 0)
            continue;                       /* time to send, give up, or ^C */
        struct icmp r;
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        long n = recvfrom(fd, &r, sizeof(r), 0, (struct sockaddr *)&from, &fl);
        if (n < 16 || r.type != 0 || ntohs(r.id) != id)
            continue;                       /* someone else's ICMP */
        uint16_t rs = ntohs(r.seq);
        long back = (long)(uint16_t)((uint16_t)seq - rs);   /* requests ago */
        if (back >= seq || back >= 65536 - 1)
            continue;                       /* not one we sent */
        uint64_t rtt = now_us() - r.sent_us;
        int dup = (answered[rs / 8] >> (rs % 8)) & 1;
        answered[rs / 8] |= (uint8_t)(1 << (rs % 8));
        if (dup)
            dups++;
        else {
            received++;
            total += rtt;
            if (rtt < min)
                min = rtt;
            if (rtt > max)
                max = rtt;
        }
        printf("%ld bytes from %s: icmp_seq=%u time=%lu.%03lu ms%s\n", n, inet_ntoa(from.sin_addr), rs,
               (unsigned long)(rtt / 1000), (unsigned long)(rtt % 1000), dup ? " (DUP!)" : "");
        fflush(stdout);
    }
    printf("--- %s ping statistics ---\n", host);
    printf("%ld packets transmitted, %ld received, ", sent, received);
    if (dups)
        printf("+%ld duplicates, ", dups);
    printf("%ld%% packet loss, time %lums\n", sent ? (sent - received) * 100 / sent : 0,
           (unsigned long)((last - start) / 1000));
    if (received)
        printf("rtt min/avg/max = %lu.%03lu/%lu.%03lu/%lu.%03lu ms\n", (unsigned long)(min / 1000),
               (unsigned long)(min % 1000), (unsigned long)(total / received / 1000),
               (unsigned long)(total / received % 1000), (unsigned long)(max / 1000),
               (unsigned long)(max % 1000));
    return received ? 0 : 1;
}
