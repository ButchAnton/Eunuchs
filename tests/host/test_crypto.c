/*
 * The cryptography of user/lib/{sha2,chacha,c25519}.c against the
 * standards' test vectors: FIPS 180-4 (SHA-256, SHA-512), RFC 8439
 * (ChaCha20, Poly1305), RFC 7748 (X25519) and RFC 8032 (Ed25519).
 */
#include <crypto.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;

static void unhex(unsigned char *out, const char *hex)
{
    for (size_t i = 0; hex[2 * i]; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (unsigned char)v;
    }
}

static void expect(const char *what, const unsigned char *got, const char *hex)
{
    unsigned char want[512];
    size_t n = strlen(hex) / 2;
    unhex(want, hex);
    checks++;
    if (memcmp(got, want, n)) {
        failures++;
        printf("FAIL %s\n  got  ", what);
        for (size_t i = 0; i < n; i++)
            printf("%02x", got[i]);
        printf("\n  want %s\n", hex);
    }
}

static void check(const char *what, int ok)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

int main(void)
{
    unsigned char out[512], key[32], nonce[8], seed[32], pk[32], sig[64], msg[256];

    sha256("abc", 3, out);
    expect("sha256 abc", out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sha512("", 0, out);
    expect("sha512 empty", out, "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
                                "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e");
    sha512("abc", 3, out);
    expect("sha512 abc", out, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    {   /* a million 'a's, in pieces that straddle blocks */
        struct sha512 s;
        sha512_init(&s);
        memset(msg, 'a', 200);
        for (int i = 0; i < 5000; i++)
            sha512_add(&s, msg, 200);
        sha512_done(&s, out);
        expect("sha512 1M a", out, "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973eb"
                                   "de0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b");
    }

    /* RFC 8439 2.4.2: counter 1, nonce 00:00:00:00:00:00:00:4a:00:00:00:00
       (djb layout: counter 1, nonce 00 00 00 4a 00 00 00 00) */
    for (int i = 0; i < 32; i++)
        key[i] = (unsigned char)i;
    unhex(nonce, "0000004a00000000");
    const char *sun = "Ladies and Gentlemen of the class of '99: If I could offer you only one "
                      "tip for the future, sunscreen would be it.";
    chacha20_xor(out, (const unsigned char *)sun, strlen(sun), key, nonce, 1);
    expect("chacha20", out, "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
                            "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
                            "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
                            "5af90bbf74a35be6b40b8eedf2785e42874d");
    chacha20_xor(out, out, strlen(sun), key, nonce, 1);
    check("chacha20 round trip", !memcmp(out, sun, strlen(sun)));

    /* RFC 8439 2.5.2 */
    unhex(key, "85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
    const char *cfrg = "Cryptographic Forum Research Group";
    poly1305(out, (const unsigned char *)cfrg, strlen(cfrg), key);
    expect("poly1305", out, "a8061dc1305136c6c22b8baf0c0127a9");
    {   /* all-ones message and key bits: exercises the final reduction */
        memset(key, 0xff, 32);
        memset(msg, 0xff, 64);
        poly1305(out, msg, 64, key);
        unsigned char again[16];
        poly1305(again, msg, 64, key);
        check("poly1305 repeatable", !memcmp(out, again, 16));
    }

    /* RFC 7748 6.1 */
    unsigned char a[32], b[32], apub[32], bpub[32], k1[32], k2[32];
    unhex(a, "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    unhex(b, "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    x25519_base(apub, a);
    expect("x25519 alice public", apub, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
    x25519_base(bpub, b);
    expect("x25519 bob public", bpub, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    x25519(k1, a, bpub);
    x25519(k2, b, apub);
    expect("x25519 shared", k1, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    check("x25519 both sides", !memcmp(k1, k2, 32));

    /* RFC 8032 7.1, tests 1 and 2 */
    unhex(seed, "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
    ed25519_public(pk, seed);
    expect("ed25519 public 1", pk, "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    ed25519_sign(sig, "", 0, seed, pk);
    expect("ed25519 sign 1", sig, "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                                  "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    check("ed25519 verify 1", ed25519_verify(sig, "", 0, pk) == 0);
    unhex(seed, "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb");
    ed25519_public(pk, seed);
    expect("ed25519 public 2", pk, "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
    msg[0] = 0x72;
    ed25519_sign(sig, msg, 1, seed, pk);
    expect("ed25519 sign 2", sig, "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                                  "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    check("ed25519 verify 2", ed25519_verify(sig, msg, 1, pk) == 0);
    msg[0] ^= 1;
    check("ed25519 rejects another message", ed25519_verify(sig, msg, 1, pk) != 0);
    msg[0] ^= 1;
    sig[40] ^= 4;
    check("ed25519 rejects a changed signature", ed25519_verify(sig, msg, 1, pk) != 0);
    sig[40] ^= 4;
    pk[3] ^= 1;
    check("ed25519 rejects another key", ed25519_verify(sig, msg, 1, pk) != 0);

    check("crypto_eq", crypto_eq("abc", "abc", 3) && !crypto_eq("abc", "abd", 3));
    printf("crypto: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
