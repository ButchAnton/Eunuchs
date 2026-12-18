/*
 * fault: run a command with kernel fault injection, or set it up.
 *
 *   fault                                    show the settings and counts
 *   fault off                                stop injecting failures
 *   fault [-k pct] [-p pct] [-b pct] [-w pct] [-a] [command [arg...]]
 *
 * -k, -p, -b and -w set the percentage of kmalloc, page allocation, disk
 * I/O and disk write (and flush) calls that fail. With a command, fault marks itself so that the
 * kernel calls of the command (and its children) may fail, then runs it;
 * other processes are not affected. -a extends the failures to every user
 * process but init. Root only: writes /proc/fault.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void)
{
    fprintf(stderr, "usage: fault [off] | [-k pct] [-p pct] [-b pct] [-w pct] [-a] [command [arg...]]\n");
    exit(2);
}

static int put(const char *s)
{
    int fd = open("/proc/fault", O_WRONLY);
    size_t n = strlen(s);
    if (fd < 0 || write(fd, s, n) != (long)n) {
        fprintf(stderr, "fault: /proc/fault: %s%s\n", strerror(errno),
                errno == EACCES ? " (root only)" : "");
        if (fd >= 0)
            close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int show(void)
{
    char b[1024];
    int fd = open("/proc/fault", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "fault: /proc/fault: %s\n", strerror(errno));
        return 1;
    }
    long n;
    while ((n = read(fd, b, sizeof(b))) > 0)
        fwrite(b, 1, (size_t)n, stdout);
    close(fd);
    return 0;
}

static const char *percent(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < 0 || v > 100) {
        fprintf(stderr, "fault: %s: not a percentage (0-100)\n", s);
        exit(2);
    }
    return s;
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return show();
    if (argc == 2 && !strcmp(argv[1], "off"))
        return put("off\n") ? 1 : 0;

    char cmd[128] = "";
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *o = argv[i];
        if (!strcmp(o, "--")) {
            i++;
            break;
        }
        if (!strcmp(o, "-a")) {
            strcat(cmd, "all\n");
            continue;
        }
        const char *point = !strcmp(o, "-k") ? "kmalloc" : !strcmp(o, "-p") ? "page"
                          : !strcmp(o, "-b") ? "blk" : !strcmp(o, "-w") ? "blkw" : NULL;
        if (!point || i + 1 >= argc)
            usage();
        size_t l = strlen(cmd);
        snprintf(cmd + l, sizeof(cmd) - l, "%s %s\n", point, percent(argv[++i]));
    }
    if (i < argc)
        strcat(cmd, "self\n");
    if (!*cmd)
        usage();
    if (put(cmd))
        return 1;
    if (i == argc)
        return 0;
    execvp(argv[i], argv + i);
    fprintf(stderr, "fault: %s: %s\n", argv[i], strerror(errno));
    return 127;
}
