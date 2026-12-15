/*
 * netstat [-tualirsN]: network state, from /proc/net/ (and the interfaces'
 * settings, for -r).
 *   sockets   -t TCP, -u UDP and raw (default: both). As on Linux, only
 *             connected sockets unless -a (all: listening ones too) or -l
 *             (only listening ones: TCP in LISTEN, unconnected UDP/raw).
 *   -i interfaces   -r routing table   -s protocol statistics
 *   -N ARP (neighbour) table
 * Sockets are shown when -t, -u, -a or -l is given, or no table is named.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <termios.h>          /* ioctl */

enum { ALL, CONNECTED, LISTENING };     /* which sockets */

static int failed;

/* 1 if a /proc/net/tcp or udp line is a listening socket. */
static int listening(const char *line, int tcp)
{
    char remote[32] = "";
    if (tcp)
        return strstr(line, " LISTEN ") != NULL;
    return sscanf(line, "%*s %*s %*s %31s", remote) == 1 && remote[0] == '*';
}

static void show_line(const char *line, int len, int first, int which, int sock, int tcp)
{
    if (!first && sock && which != ALL) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "%.*s", len, line);
        if (listening(tmp, tcp) != (which == LISTENING))
            return;
    }
    fwrite(line, 1, (size_t)len, stdout);
}

/* A /proc/net file under a title; for sockets, only the lines wanted. */
static void show(const char *title, const char *path, int which, int sock, int tcp)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        eprintf("netstat: %s: %s\n", path, strerror(errno));
        failed = 1;
        return;
    }
    printf("%s\n", title);
    char buf[4096];
    int have = 0, first = 1;
    long n;
    while ((n = read(fd, buf + have, sizeof(buf) - (size_t)have)) > 0) {
        have += (int)n;
        int start = 0;
        for (int i = 0; i < have; i++)
            if (buf[i] == '\n') {
                show_line(buf + start, i + 1 - start, first, which, sock, tcp);
                first = 0;
                start = i + 1;
            }
        if (start == 0 && have == (int)sizeof(buf)) {
            show_line(buf, have, first, ALL, sock, tcp);   /* a very long line */
            start = have;
        }
        memmove(buf, buf + start, (size_t)(have - start));
        have -= start;
    }
    if (have)
        show_line(buf, have, first, which, sock, tcp);
    close(fd);
}

static const char *ip(uint32_t a, char *out)
{
    struct in_addr x = { htonl(a) };
    strcpy(out, inet_ntoa(x));
    return out;
}

/* Routes as the kernel chooses them: each interface's own network, and the
   default route through the gateway. */
static void routes(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        eprintf("netstat: socket: %s\n", strerror(errno));
        failed = 1;
        return;
    }
    printf("Routing table:\n");
    printf("Destination     Gateway         Genmask         Flags Iface\n");
    struct netif_req r;
    memset(&r, 0, sizeof(r));
    char a[16], b[16], c[16];
    for (r.index = 0;; r.index++) {
        int idx = r.index;
        if (ioctl(s, NET_IOC_GETIF, &r) < 0)
            break;
        if (r.up && r.gateway)
            printf("%-15s %-15s %-15s %-5s %s\n", ip(0, a), ip(r.gateway, b), ip(0, c), "UG", r.name);
        if (r.up)
            printf("%-15s %-15s %-15s %-5s %s\n", ip(r.addr & r.netmask, a), ip(0, b), ip(r.netmask, c),
                   "U", r.name);
        r.index = idx;
    }
    close(s);
}

int main(int argc, char **argv)
{
    int t = 0, u = 0, s = 0, i = 0, r = 0, n = 0, which = CONNECTED;
    for (int k = 1; k < argc; k++) {
        if (argv[k][0] != '-' || !argv[k][1])
            goto usage;
        for (const char *c = argv[k] + 1; *c; c++) {
            switch (*c) {
            case 't': t = 1; break;
            case 'u': u = 1; break;
            case 'a': which = ALL; break;
            case 'l': which = LISTENING; break;
            case 's': s = 1; break;
            case 'i': i = 1; break;
            case 'r': r = 1; break;
            case 'N': n = 1; break;
            default:
                eprintf("netstat: unknown option -%c\n", *c);
                goto usage;
            }
        }
    }
    if (!t && !u && (which != CONNECTED || (!s && !i && !r && !n)))
        t = u = 1;
    if (t)
        show("TCP connections:", "/proc/net/tcp", which, 1, 1);
    if (u)
        show("UDP and raw sockets:", "/proc/net/udp", which, 1, 0);
    fflush(stdout);
    if (i)
        show("Interfaces:", "/proc/net/dev", ALL, 0, 0);
    if (r)
        routes();
    if (n)
        show("ARP table:", "/proc/net/arp", ALL, 0, 0);
    if (s)
        show("Statistics:", "/proc/net/stats", ALL, 0, 0);
    return failed;
usage:
    eprintf("usage: netstat [-tual] [-i] [-r] [-s] [-N]\n");
    return 2;
}
