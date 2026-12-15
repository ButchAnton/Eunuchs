/* Host test for user/lib/crypt.c: SHA-256 crypt ("$5$") against hashes
   made by `openssl passwd -5`. */
#include <crypt.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;

static void check(const char *key, const char *setting, const char *want)
{
    const char *got = crypt(key, setting);
    checks++;
    if (!got || strcmp(got, want)) {
        failures++;
        fprintf(stderr, "crypt(\"%s\", \"%s\") gave %s, want %s\n", key, setting, got ? got : "NULL", want);
    }
}

int main(void)
{
    check("Hello world!", "$5$saltstring", "$5$saltstring$5B8vYYiY.CVt1RlTTf8KbXBH3hsxY/GNooZaBBGWEc5");
    check("Hello world!", "$5$rounds=10000$saltstringsaltstring",
          "$5$rounds=10000$saltstringsaltst$3xv.VbSHBb41AL9AvLeujZkZRBAwqFMz2.opqey6IcA");
    check("This is just a test", "$5$rounds=5000$toolongsaltstring",
          "$5$rounds=5000$toolongsaltstrin$Un/5jzAHMgOGZ5.mWJpuVolil07guHPvOW8mGRcvxa5");
    check("a very much longer text to encrypt.  This one even stretches over morethan one line.",
          "$5$rounds=1400$anotherlongsaltstring",
          "$5$rounds=1400$anotherlongsalts$Rx.j8H.h8HjEDGomFU8bDkXm3XIUnzyxf12oP84Bnq1");
    check("pw", "$5$x$", "$5$x$/cBhd5GcW3piDgPuh0MUtkW8cGNHV1SzlwHMIYtAf73");
    /* a whole hash works as the setting: that is how passwords are checked */
    check("pw", "$5$x$/cBhd5GcW3piDgPuh0MUtkW8cGNHV1SzlwHMIYtAf73", "$5$x$/cBhd5GcW3piDgPuh0MUtkW8cGNHV1SzlwHMIYtAf73");
    checks++;
    if (crypt("pw", "ab") != NULL)      /* DES: not supported */
        failures++, fprintf(stderr, "crypt with a DES salt should fail\n");
    const char *s = crypt_gensalt_sha256();
    checks++;
    if (strncmp(s, "$5$", 3) || strlen(s) != 20 || s[19] != '$')
        failures++, fprintf(stderr, "crypt_gensalt_sha256 gave %s\n", s);
    printf("crypt: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
