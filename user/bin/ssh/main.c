/* ssh, sshd and ssh-keygen are one program; the name it runs as picks. */
#include <string.h>

int ssh_main(int argc, char **argv);
int sshd_main(int argc, char **argv);
int keygen_main(int argc, char **argv);

int main(int argc, char **argv)
{
    const char *name = argv[0] ? argv[0] : "ssh";
    const char *slash = strrchr(name, '/');
    if (slash)
        name = slash + 1;
    if (!strcmp(name, "sshd"))
        return sshd_main(argc, argv);
    if (!strcmp(name, "ssh-keygen"))
        return keygen_main(argc, argv);
    return ssh_main(argc, argv);
}
