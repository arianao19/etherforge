#include "auth.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void hex(const char *text, uint8_t *out, size_t len)
{
    assert(strlen(text) == 2 * len);
    for (size_t i = 0; i < len; i++) {
        unsigned v = 0;
        assert(sscanf(text + 2 * i, "%2x", &v) == 1);
        out[i] = (uint8_t)v;
    }
}

static void expect_digest(const uint8_t got[32], const char *want)
{
    uint8_t bytes[32];
    hex(want, bytes, 32);
    assert(!memcmp(got, bytes, 32));
}

int main(void)
{
    // Vectors: Python hashlib/hmac (incl. the length sweep), RFC 4231 case 2 and 6, RFC 8439 2.4.2.
    uint8_t digest[32];
    sf_sha256("abc", 3, digest);
    expect_digest(digest, "ba7816bf8f01cfea414140de5dae2223"
                          "b00361a396177a9cb410ff61f20015ad");
    static uint8_t many[1000];
    memset(many, 'a', sizeof many);
    sf_sha256(many, sizeof many, digest);
    expect_digest(digest, "41edece42d63e8d9bf515a9ba6932e1c"
                          "20cbc9f5a5d134645adb5db1b9737ea3");
    // Every length 0..199 (all padding boundaries: 55, 56, 63, 64, ...):
    // hash each message, then hash the concatenated digests.
    static uint8_t chain[200 * 32];
    for (unsigned n = 0; n < 200; n++) {
        for (unsigned i = 0; i < n; i++)
            many[i] = (uint8_t)(i * 7 + n);
        sf_sha256(many, n, chain + 32 * n);
    }
    sf_sha256(chain, sizeof chain, digest);
    expect_digest(digest, "8c7c9ff69da76fc28823a1cb97268672"
                          "663e628e1ea955868b16db46bab0545d");
    // 256 MiB: the bit count needs 32 bits, so the high length word (bits
    // >> 32) is 0 and the low one 2^31. Python:
    // hashlib.sha256(bytes(1 << 28)).hexdigest()
    uint8_t *zeros = calloc((size_t)1 << 28, 1);
    assert(zeros);
    sf_sha256(zeros, (size_t)1 << 28, digest);
    free(zeros);
    expect_digest(digest, "a6d72ac7690f53be6ae46ba88506bd97"
                          "302a093f7108472bd9efc3cefda06484");
    const char *jefe = "what do ya want for nothing?";
    sf_hmac_sha256((const uint8_t *)"Jefe", 4, jefe, strlen(jefe), digest);
    expect_digest(digest, "5bdcc146bf60754e6a042426089575c7"
                          "5a003f089d2739839dec58b964ec3843");
    uint8_t long_key[131];
    memset(long_key, 0xaa, sizeof long_key);
    const char *msg = "Test Using Larger Than Block-Size Key - Hash Key First";
    sf_hmac_sha256(long_key, sizeof long_key, msg, strlen(msg), digest);
    expect_digest(digest, "60e431591ee0b67f0d8a26aacbf5b77f"
                          "8e0bc6213728c5140546040f0ee37f54");

    uint8_t key[32], nonce[12] = {0, 0, 0, 0, 0, 0, 0, 0x4a, 0, 0, 0, 0};
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    char text[] = "Ladies and Gentlemen of the class of '99: If I could offer "
                  "you only one tip for the future, sunscreen would be it.";
    uint8_t want[sizeof text - 1];
    hex("6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
        "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
        "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
        "5af90bbf74a35be6b40b8eedf2785e42874d",
        want, sizeof want);
    sf_chacha20(key, nonce, 1, (uint8_t *)text, sizeof want);
    assert(!memcmp(text, want, sizeof want));

    // One connection: both ends derive the same keys from the transcript.
    uint8_t psk[32], hello[80];
    memset(psk, 7, sizeof psk);
    for (unsigned i = 0; i < sizeof hello; i++)
        hello[i] = (uint8_t)(i * 5 + 1);
    SfAuth a, b;
    assert(!sf_auth_init(&a, psk, 31, hello, sizeof hello, true));
    assert(!sf_auth_init(&a, NULL, sizeof psk, hello, sizeof hello, true));
    assert(!sf_auth_init(&a, psk, sizeof psk, hello, 0, true));
    assert(sf_auth_init(&a, psk, sizeof psk, hello, sizeof hello, true));
    assert(sf_auth_init(&b, psk, sizeof psk, hello, sizeof hello, false));
    assert(!memcmp(&a.tx, &b.rx, sizeof a.tx) &&
           !memcmp(&a.rx, &b.tx, sizeof a.rx));
    // Four different keys: direction and use never share one.
    const uint8_t *keys[4] = {a.tx.enc, a.tx.mac, a.rx.enc, a.rx.mac};
    for (unsigned i = 0; i < 4; i++)
        for (unsigned j = 0; j < i; j++)
            assert(memcmp(keys[i], keys[j], 32));

    uint8_t data[8], wire[8], tag[SF_AUTH_TAG];
    memcpy(data, "hello...", 8);
    assert(sf_auth_seal(&a.tx, data, 8, tag) && a.tx.counter == 1);
    assert(memcmp(data, "hello...", 8)); // encrypted
    memcpy(wire, data, 8);
    // Any flipped bit of data or tag is refused and changes nothing.
    for (unsigned bit = 0; bit < 8 * (8 + SF_AUTH_TAG); bit++) {
        uint8_t *at = bit < 64 ? &data[bit / 8] : &tag[bit / 8 - 8];
        *at ^= (uint8_t)(1u << bit % 8);
        assert(!sf_auth_open(&b.rx, data, 8, tag) && !b.rx.counter);
        *at ^= (uint8_t)(1u << bit % 8);
    }
    assert(!sf_auth_open(&b.rx, data, 7, tag)); // cut
    assert(!sf_auth_open(&a.rx, data, 8, tag)); // reflected to its sender
    assert(sf_auth_open(&b.rx, data, 8, tag) && !memcmp(data, "hello...", 8));
    memcpy(data, wire, 8);
    assert(!sf_auth_open(&b.rx, data, 8, tag)); // repeated
    // A frame left out: the next one does not open.
    assert(sf_auth_seal(&a.tx, data, 8, tag) && sf_auth_seal(&a.tx, data, 8, tag));
    assert(!sf_auth_open(&b.rx, data, 8, tag));

    // Another key, or a transcript with one other bit (a new nonce, another
    // session id), opens nothing.
    SfAuth c;
    uint8_t other[32];
    memset(other, 8, sizeof other);
    assert(sf_auth_init(&c, other, sizeof other, hello, sizeof hello, false));
    memcpy(data, wire, 8);
    assert(memcmp(&c.rx, &b.rx, 64));
    hello[79] ^= 1;
    assert(sf_auth_init(&c, psk, sizeof psk, hello, sizeof hello, false));
    assert(memcmp(c.rx.enc, a.tx.enc, 32) && memcmp(c.rx.mac, a.tx.mac, 32));

    // The counter uses all 64 bits and never wraps.
    a.tx.counter = b.rx.counter = UINT64_C(0x100000000);
    assert(sf_auth_seal(&a.tx, data, 8, tag));
    b.rx.counter = 0;
    assert(!sf_auth_open(&b.rx, data, 8, tag));
    b.rx.counter = UINT64_C(0x100000000);
    assert(sf_auth_open(&b.rx, data, 8, tag));
    a.tx.counter = b.rx.counter = UINT64_MAX;
    assert(!sf_auth_seal(&a.tx, data, 8, tag) &&
           !sf_auth_open(&b.rx, data, 8, tag));
    sf_auth_wipe(&a, sizeof a);
    for (unsigned i = 0; i < sizeof a; i++)
        assert(!((const uint8_t *)&a)[i]);

    // HMAC key lengths at the block edge (64 is used as is, not hashed) and
    // the empty key; expected values from Python's hmac module.
    uint8_t block_key[64];
    for (int i = 0; i < 64; i++)
        block_key[i] = (uint8_t)i;
    const char *one_block = "exactly one block of key";
    sf_hmac_sha256(block_key, sizeof block_key, one_block, strlen(one_block),
                   digest);
    expect_digest(digest, "aed89a53f83495834369f6c764db660e"
                          "0e41d224347eb2b6f2054241399e36e2");
    sf_hmac_sha256(block_key, 0, "", 0, digest);
    expect_digest(digest, "b613679a0814d9ec772f95d778c35fc5"
                          "ff1697c493715653c6c712144292c5ad");
    puts("auth tests passed");
    return 0;
}
