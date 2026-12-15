/*
 * httpd [-p port] [-r root]: a small HTTP/1.0 server (default port 80,
 * root /www; make run forwards localhost:8080 on the Mac to it).
 *   /            root/index.html
 *   /proc/...    live kernel state (any procfs file), as text
 *   /path        a file under root; a directory gets a listing
 * One child process per connection; one log line per request (errors go to
 * stderr). Files are streamed, whatever their size; HEAD gets the headers
 * GET would, with no body. A path with a ".." component, or one that
 * resolves (through symbolic links) to outside root, is refused.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char body[65536];
static char root_real[PATH_MAX];            /* the root, links resolved */

static int send_all(int c, const char *p, long n)
{
    while (n > 0) {
        long w = write(c, p, (size_t)n);
        if (w <= 0)
            return -1;
        p += w;
        n -= w;
    }
    return 0;
}

/* The status line and headers for a body of len bytes. */
static void header(int c, int code, const char *type, long len)
{
    char hdr[256];
    const char *msg = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 403 ? "Forbidden"
                                                                                  : "Bad Request";
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.0 %d %s\r\nServer: Eunuchs httpd\r\nContent-Type: %s\r\n"
                     "Content-Length: %ld\r\nConnection: close\r\n\r\n", code, msg, type, len);
    send_all(c, hdr, n);
}

/* A whole reply; the body is left out for HEAD. */
static void respond(int c, int head, int code, const char *type, const char *data, long len)
{
    header(c, code, type, len);
    if (!head)
        send_all(c, data, len);
}

static const char *type_of(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (dot && (!strcmp(dot, ".html") || !strcmp(dot, ".htm")))
        return "text/html";
    if (dot && !strcmp(dot, ".css"))
        return "text/css";
    return "text/plain; charset=utf-8";
}

/* 1 if a component of path is "..". */
static int has_dotdot(const char *path)
{
    for (const char *p = path; *p;) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 2 && p[0] == '.' && p[1] == '.')
            return 1;
        p += n + (e != NULL);
    }
    return 0;
}

/* 1 if file, its links resolved, is within dir (also resolved). */
static int inside(const char *file, const char *dir)
{
    char real[PATH_MAX];
    if (!realpath(file, real))
        return errno == ENOENT;         /* missing: the open will say so */
    size_t n = strlen(dir);
    if (n == 1)
        return 1;                       /* the root is / */
    return !strncmp(real, dir, n) && (real[n] == '/' || real[n] == '\0');
}

/* Append to body at *len, cutting at its end; 0 once it is full. */
static int add(long *len, const char *fmt, ...)
{
    long room = (long)sizeof(body) - *len;
    if (room <= 1)
        return 0;
    va_list ap;
    va_start(ap, fmt);
    long n = vsnprintf(body + *len, (size_t)room, fmt, ap);
    va_end(ap);
    if (n >= room) {
        *len = (long)sizeof(body) - 1;
        return 0;
    }
    *len += n;
    return 1;
}

/* A file: streamed, its length from fstat; or (procfs files, whose size is
   0) read whole first. Returns the body length, or -1 if it cannot be read. */
static long send_file(int c, int head, const char *file, int fd, long size)
{
    if (size > 0) {
        header(c, 200, type_of(file), size);
        if (head)
            return size;
        long sent = 0, n;
        while (sent < size && (n = read(fd, body, sizeof(body))) > 0) {
            if (n > size - sent)
                n = size - sent;            /* it grew: send what we announced */
            if (send_all(c, body, n) < 0)
                break;
            sent += n;
        }
        return sent;
    }
    char *buf = NULL;
    long len = 0, cap = 0, n;
    for (;;) {
        if (len == cap) {
            char *nb = realloc(buf, (size_t)(cap = cap ? cap * 2 : 16384));
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
        }
        if ((n = read(fd, buf + len, (size_t)(cap - len))) <= 0)
            break;
        len += n;
    }
    if (n < 0) {
        free(buf);
        return -1;
    }
    respond(c, head, 200, type_of(file), buf, len);
    free(buf);
    return len;
}

static int handle(int c, const char *root, const char *peer)
{
    char req[2048];
    int n = 0;
    while (n < (int)sizeof(req) - 1) {
        long r = read(c, req + n, sizeof(req) - 1 - (size_t)n);
        if (r <= 0)
            break;
        n += (int)r;
        req[n] = '\0';
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
            break;
    }
    req[n] = '\0';
    char method[8] = "", path[256] = "";
    char *sp = strchr(req, ' ');
    if (!sp || sp - req >= (long)sizeof(method)) {
        respond(c, 0, 400, "text/plain", "bad request\n", 12);
        return 400;
    }
    memcpy(method, req, (size_t)(sp - req));
    char *p = sp + 1, *end = p;
    while (*end && *end != ' ' && *end != '?' && *end != '\r' && *end != '\n')
        end++;
    if (end - p >= (long)sizeof(path))
        end = p + sizeof(path) - 1;
    memcpy(path, p, (size_t)(end - p));
    int code, head = !strcmp(method, "HEAD");
    long len = 0;
    if (strcmp(method, "GET") && !head) {
        respond(c, 0, 400, "text/plain", "only GET\n", 9);
        code = 400;
    } else if (path[0] != '/') {
        respond(c, head, 400, "text/plain", "bad request\n", 12);
        len = 12;
        code = 400;
    } else if (has_dotdot(path)) {
        respond(c, head, 403, "text/plain", "forbidden\n", 10);
        len = 10;
        code = 403;
    } else {
        char file[320];
        int proc = !strncmp(path, "/proc/", 6);
        if (proc)
            snprintf(file, sizeof(file), "%s", path);
        else
            snprintf(file, sizeof(file), "%s%s", root, strcmp(path, "/") ? path : "/index.html");
        struct stat st;
        int fd = -1;
        if (!inside(file, proc ? "/proc" : root_real)) {
            respond(c, head, 403, "text/plain", "forbidden\n", 10);
            len = 10;
            code = 403;
        } else if (stat(file, &st) == 0 && S_ISDIR(st.st_mode)) {
            DIR *d = opendir(file);
            struct dirent *de;
            const char *slash = path[strlen(path) - 1] == '/' ? "" : "/";
            add(&len, "<html><body><h1>%s</h1><ul>\n", path);
            while (d && (de = readdir(d)) != NULL &&
                   add(&len, "<li><a href=\"%s%s%s\">%s</a></li>\n", path, slash, de->d_name, de->d_name))
                ;
            if (d)
                closedir(d);
            add(&len, "</ul></body></html>\n");
            respond(c, head, 200, "text/html", body, len);
            code = 200;
        } else if ((fd = open(file, O_RDONLY)) >= 0 && fstat(fd, &st) == 0 &&
                   (len = send_file(c, head, file, fd, (long)st.st_size)) >= 0) {
            code = 200;
        } else {
            len = snprintf(body, sizeof(body), "404: %s not found\n", path);
            respond(c, head, 404, "text/plain", body, len);
            code = 404;
        }
        if (fd >= 0)
            close(fd);
    }
    printf("httpd: %s %s %s -> %d, %ld bytes\n", peer, method, path, code, len);
    fflush_stdout();
    return code;
}

int main(int argc, char **argv)
{
    int port = 80;
    const char *root = "/www";
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-p"))
            port = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-r"))
            root = argv[i + 1];
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 16) < 0) {
        eprintf("httpd: port %d: %s\n", port, strerror(errno));
        return 1;
    }
    if (!realpath(root, root_real))
        snprintf(root_real, sizeof(root_real), "%s", root);
    printf("httpd: serving %s on port %d\n", root, port);
    fflush_stdout();
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int c = accept(s, (struct sockaddr *)&peer, &pl);
        while (waitpid(-1, 0, WNOHANG) > 0)
            ;
        if (c < 0) {
            if (errno != EINTR)
                eprintf("httpd: accept: %s\n", strerror(errno));
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(s);
            char who[32];
            snprintf(who, sizeof(who), "%s:%d", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
            handle(c, root, who);
            close(c);
            _exit(0);
        }
        close(c);
    }
}
