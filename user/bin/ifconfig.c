/*
 * ifconfig                                   show interfaces
 * ifconfig IFACE                             show one interface
 * ifconfig IFACE [ADDR] [netmask M] [gw G] [up|down]   configure (root),
 *                                            then show them all
 *
 * Every setting is checked before any is made: a bad address or a missing
 * value changes nothing and exits with status 1 (2 for a usage error).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <termios.h>          /* ioctl */

static const char *ip(uint32_t a)
{
    struct in_addr x = { htonl(a) };
    return inet_ntoa(x);
}

/* An address into *out; 0 (with a message) if it isn't one. */
static int parse(const char *s, uint32_t *out)
{
    struct in_addr a;
    if (!inet_aton(s, &a)) {
        eprintf("ifconfig: bad address %s\n", s);
        return 0;
    }
    *out = ntohl(a.s_addr);
    return 1;
}

static int usage(void)
{
    eprintf("usage: ifconfig [IFACE [ADDR] [netmask M] [gw G] [up|down]]\n");
    return 2;
}

static void show(const struct netif_req *r)
{
    printf("%s: flags=<%s%s>  mtu %u\n", r->name, r->up ? "UP" : "DOWN",
           r->has_mac ? "" : ",LOOPBACK", r->mtu);
    printf("        inet %s", ip(r->addr));
    printf("  netmask %s", ip(r->netmask));
    if (r->gateway)
        printf("  gateway %s", ip(r->gateway));
    printf("\n");
    if (r->has_mac)
        printf("        ether %02x:%02x:%02x:%02x:%02x:%02x\n", r->mac[0], r->mac[1], r->mac[2],
               r->mac[3], r->mac[4], r->mac[5]);
    printf("        RX packets %lu  bytes %lu  dropped %lu\n", (unsigned long)r->rx_packets,
           (unsigned long)r->rx_bytes, (unsigned long)r->rx_dropped);
    printf("        TX packets %lu  bytes %lu  dropped %lu\n", (unsigned long)r->tx_packets,
           (unsigned long)r->tx_bytes, (unsigned long)r->tx_dropped);
}

static int show_all(int s)
{
    struct netif_req r;
    memset(&r, 0, sizeof(r));
    for (r.index = 0;; r.index++) {
        int idx = r.index;
        if (ioctl(s, NET_IOC_GETIF, &r) < 0)
            break;
        show(&r);
        r.index = idx;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        eprintf("ifconfig: socket: %s\n", strerror(errno));
        return 1;
    }
    struct netif_req r;
    memset(&r, 0, sizeof(r));
    if (argc == 1)
        return show_all(s);
    if (argv[1][0] == '-')
        return usage();
    int found = 0;
    for (r.index = 0; ioctl(s, NET_IOC_GETIF, &r) == 0; r.index++)
        if (!strcmp(r.name, argv[1])) {
            found = 1;
            break;
        }
    if (!found) {
        eprintf("ifconfig: no interface %s\n", argv[1]);
        return 1;
    }
    if (argc == 2) {
        show(&r);
        return 0;
    }
    struct netif_req want = r;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "up"))
            want.up = 1;
        else if (!strcmp(argv[i], "down"))
            want.up = 0;
        else if (!strcmp(argv[i], "netmask") || !strcmp(argv[i], "gw")) {
            if (i + 1 >= argc) {
                eprintf("ifconfig: %s needs an address\n", argv[i]);
                return usage();
            }
            if (!parse(argv[i + 1], argv[i][0] == 'n' ? &want.netmask : &want.gateway))
                return 1;
            i++;
        } else if (!parse(argv[i], &want.addr))
            return 1;
    }
    if (ioctl(s, NET_IOC_SETIF, &want) < 0) {
        eprintf("ifconfig: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    return show_all(s);
}
