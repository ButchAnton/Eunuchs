/*
 * ssh-keygen [-q] [-t ed25519] [-f file] [-N ""] [-C comment]
 * ssh-keygen -l [-f file]       show a key's fingerprint
 * ssh-keygen -y [-f file]       print a private key's public line
 *
 * Keys are Ed25519 in OpenSSH's own file formats, so they move freely
 * between Eunuchs and other systems. The private key is written
 * unencrypted: passphrases are not supported, and -N may only be empty.
 */
#include "ssh.h"
#include <crypto.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int usage(void)
{
    fprintf(stderr, "usage: ssh-keygen [-q] [-t ed25519] [-f file] [-N \"\"] [-C comment]\n"
                    "       ssh-keygen -l [-f file]\n"
                    "       ssh-keygen -y [-f file]\n");
    return 2;
}

/* The art of a fingerprint is left out; just the hash. */
static int show_fingerprint(const char *path)
{
    unsigned char pk[32];
    char line[1024], err[256], comment[128] = "";
    struct key k;
    if (key_load(path, &k, err, sizeof(err)) == 0) {
        memcpy(pk, k.pk, 32);
        snprintf(comment, sizeof(comment), "%s", k.comment);
        crypto_wipe(k.seed, 32);
    } else {
        char pub[300];
        snprintf(pub, sizeof(pub), "%s.pub", path);
        FILE *f = fopen(path, "r");
        if (f && fgets(line, sizeof(line), f) && parse_public_line(line, pk)) {
            /* the comment is what follows the base64 */
            char *sp = strstr(line, "ssh-ed25519 ");
            sp = sp ? strchr(sp + 12, ' ') : NULL;
            if (sp) {
                snprintf(comment, sizeof(comment), "%s", sp + 1);
                comment[strcspn(comment, "\r\n")] = 0;
            }
        } else {
            if (f)
                fclose(f);
            f = fopen(pub, "r");
            if (!f || !fgets(line, sizeof(line), f) || !parse_public_line(line, pk)) {
                fprintf(stderr, "ssh-keygen: %s: not a key file\n", path);
                if (f)
                    fclose(f);
                return 1;
            }
        }
        if (f)
            fclose(f);
    }
    char *fp = key_fingerprint(pk);
    printf("256 %s %s (ED25519)\n", fp, *comment ? comment : "no comment");
    free(fp);
    return 0;
}

int keygen_main(int argc, char **argv)
{
    progname = "ssh-keygen";
    const char *path = NULL, *comment = NULL;
    bool quiet = false, list = false, public_only = false;
    char defpath[256], host[64] = "eunuchs", defcomment[160];
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-q"))
            quiet = true;
        else if (!strcmp(a, "-l"))
            list = true;
        else if (!strcmp(a, "-y"))
            public_only = true;
        else if (!strcmp(a, "-t") && i + 1 < argc) {
            if (strcmp(argv[++i], "ed25519")) {
                fprintf(stderr, "ssh-keygen: only ed25519 keys are supported\n");
                return 1;
            }
        } else if (!strcmp(a, "-f") && i + 1 < argc)
            path = argv[++i];
        else if (!strcmp(a, "-C") && i + 1 < argc)
            comment = argv[++i];
        else if (!strcmp(a, "-N") && i + 1 < argc) {
            if (*argv[++i]) {
                fprintf(stderr, "ssh-keygen: passphrases are not supported; use -N \"\"\n");
                return 1;
            }
        } else
            return usage();
    }
    struct passwd *pw = getpwuid(getuid());
    const char *home = getenv("HOME");
    if (!home || !*home)
        home = pw ? pw->pw_dir : "/";
    if (!path) {
        snprintf(defpath, sizeof(defpath), "%s/.ssh/id_ed25519", home);
        path = defpath;
    }
    if (list)
        return show_fingerprint(path);
    if (public_only) {
        struct key k;
        char err[256];
        if (key_load(path, &k, err, sizeof(err))) {
            fprintf(stderr, "ssh-keygen: %s\n", err);
            return 1;
        }
        char *line = key_public_line(k.pk, k.comment);
        printf("%s\n", line);
        free(line);
        crypto_wipe(k.seed, 32);
        return 0;
    }

    if (path == defpath) {              /* ~/.ssh, private to the user */
        char dir[256];
        snprintf(dir, sizeof(dir), "%s/.ssh", home);
        if (mkdir(dir, 0700) == 0 && !quiet)
            printf("Created directory '%s'.\n", dir);
    }
    if (access(path, F_OK) == 0) {
        fprintf(stderr, "ssh-keygen: %s already exists\n", path);
        return 1;
    }
    if (!comment) {
        gethostname(host, sizeof(host));
        snprintf(defcomment, sizeof(defcomment), "%s@%s", pw ? pw->pw_name : "user", host);
        comment = defcomment;
    }
    if (!quiet)
        printf("Generating public/private ed25519 key pair.\n");
    struct key k;
    random_bytes(k.seed, 32);
    ed25519_public(k.pk, k.seed);
    snprintf(k.comment, sizeof(k.comment), "%s", comment);
    if (key_save(path, &k) < 0) {
        fprintf(stderr, "ssh-keygen: cannot write %s: %s\n", path, strerror(errno));
        return 1;
    }
    crypto_wipe(k.seed, 32);
    if (!quiet) {
        char *fp = key_fingerprint(k.pk);
        printf("Your identification has been saved in %s\n", path);
        printf("Your public key has been saved in %s.pub\n", path);
        printf("The key fingerprint is:\n%s %s\n", fp, k.comment);
        free(fp);
    }
    return 0;
}
