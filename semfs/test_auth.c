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

    // Seal/open round trip, tamper, wrong key, replayed epoch.
    uint8_t psk[32];
    memset(psk, 7, sizeof psk);
    SfAuth a, b;
    assert(!sf_auth_init(&a, psk, 16, 1, 2, 1, 0));
    assert(!sf_auth_init(&a, psk, sizeof psk, 1, 1, 1, 0));
    assert(sf_auth_init(&a, psk, sizeof psk, 1, 2, 5, 0));
    assert(sf_auth_init(&b, psk, sizeof psk, 2, 1, 1, 0));
    uint8_t wire[128], plain[128];
    size_t wire_len = 0, plain_len = 0;
    bool advanced = false;
    assert(sf_auth_seal(&a, (const uint8_t *)"hello", 5, wire, sizeof wire,
                        &wire_len) &&
           wire_len == 5 + SF_AUTH_OVERHEAD);
    assert(memcmp(wire + 12, "hello", 5)); // encrypted on the wire
    assert(sf_auth_open(&b, wire, wire_len, plain, sizeof plain, &plain_len,
                        &advanced) &&
           advanced && b.peer_epoch == 5 && plain_len == 5 &&
           !memcmp(plain, "hello", 5));
    // The same packet again is a replay inside the epoch.
    assert(!sf_auth_open(&b, wire, wire_len, plain, sizeof plain, &plain_len,
                         &advanced));
    wire[13] ^= 1;
    assert(!sf_auth_open(&b, wire, wire_len, plain, sizeof plain, &plain_len,
                         &advanced));
    wire[13] ^= 1;
    // a's own direction keys cannot open its packets (reflection).
    assert(!sf_auth_open(&a, wire, wire_len, plain, sizeof plain, &plain_len,
                         &advanced));
    SfAuth wrong;
    uint8_t other[32];
    memset(other, 8, sizeof other);
    assert(sf_auth_init(&wrong, other, sizeof other, 2, 1, 1, 0));
    assert(!sf_auth_open(&wrong, wire, wire_len, plain, sizeof plain,
                         &plain_len, &advanced));
    // Peer restarted with epoch 6: packets from epoch 5 are now replays.
    SfAuth a2;
    assert(sf_auth_init(&a2, psk, sizeof psk, 1, 2, 6, 0));
    uint8_t fresh[64];
    size_t fresh_len = 0;
    assert(sf_auth_seal(&a2, (const uint8_t *)"x", 1, fresh, sizeof fresh,
                        &fresh_len));
    assert(sf_auth_open(&b, fresh, fresh_len, plain, sizeof plain, &plain_len,
                        &advanced) &&
           advanced && b.peer_epoch == 6);
    assert(!sf_auth_open(&b, wire, wire_len, plain, sizeof plain, &plain_len,
                         &advanced));
    // Sliding window: reordered packets pass once, old or repeated ones fail.
    uint8_t burst[70][64];
    size_t burst_len[70];
    for (unsigned i = 0; i < 70; i++)
        assert(sf_auth_seal(&a2, (const uint8_t *)"w", 1, burst[i],
                            sizeof burst[i], &burst_len[i]));
    assert(sf_auth_open(&b, burst[69], burst_len[69], plain, sizeof plain,
                        &plain_len, &advanced)); // newest first
    assert(sf_auth_open(&b, burst[20], burst_len[20], plain, sizeof plain,
                        &plain_len, &advanced)); // late, inside the window
    assert(!sf_auth_open(&b, burst[20], burst_len[20], plain, sizeof plain,
                         &plain_len, &advanced)); // repeated
    assert(!sf_auth_open(&b, burst[3], burst_len[3], plain, sizeof plain,
                         &plain_len, &advanced)); // older than 64 packets
    // The window edge: 63 behind the newest still opens, 64 behind does not.
    assert(sf_auth_open(&b, burst[6], burst_len[6], plain, sizeof plain,
                        &plain_len, &advanced));
    assert(!sf_auth_open(&b, burst[5], burst_len[5], plain, sizeof plain,
                         &plain_len, &advanced));
    // One node, two links, same PSK and epoch: keys and nonces must differ,
    // and a packet sealed for peer 2 must not open at peer 3.
    SfAuth to2, to3, at3;
    assert(sf_auth_init(&to2, psk, sizeof psk, 1, 2, 9, 0));
    assert(sf_auth_init(&to3, psk, sizeof psk, 1, 3, 9, 0));
    assert(sf_auth_init(&at3, psk, sizeof psk, 3, 1, 1, 0));
    assert(memcmp(to2.out.enc, to3.out.enc, 32) &&
           memcmp(to2.out.mac, to3.out.mac, 32));
    uint8_t for2[64];
    size_t for2_len = 0;
    assert(sf_auth_seal(&to2, (const uint8_t *)"secret", 6, for2, sizeof for2,
                        &for2_len));
    assert(!sf_auth_open(&at3, for2, for2_len, plain, sizeof plain,
                         &plain_len, &advanced));
    // The TCP channel starts its counter at 0 too: its keys must differ, and
    // its packets must open only on the same channel.
    SfAuth bulk2, bulk_at2;
    assert(sf_auth_init_channel(&bulk2, psk, sizeof psk, 1, 2, 9, 0, 'b'));
    assert(sf_auth_init_channel(&bulk_at2, psk, sizeof psk, 2, 1, 1, 0, 'b'));
    assert(memcmp(bulk2.out.enc, to2.out.enc, 32) &&
           memcmp(bulk2.out.mac, to2.out.mac, 32));
    assert(sf_auth_seal(&bulk2, (const uint8_t *)"bulk", 4, for2, sizeof for2,
                        &for2_len));
    SfAuth udp_at2 = b;
    assert(!sf_auth_open(&udp_at2, for2, for2_len, plain, sizeof plain,
                         &plain_len, &advanced));
    assert(sf_auth_open(&bulk_at2, for2, for2_len, plain, sizeof plain,
                        &plain_len, &advanced) &&
           plain_len == 4 && !memcmp(plain, "bulk", 4));
    // In-place open (out aliases in) still decrypts.
    assert(sf_auth_seal(&a2, (const uint8_t *)"again", 5, fresh,
                        sizeof fresh, &fresh_len));
    assert(sf_auth_open(&b, fresh, fresh_len, fresh, sizeof fresh, &plain_len,
                        &advanced) &&
           plain_len == 5 && !memcmp(fresh, "again", 5));
    // A restarted receiver reads the peer epoch back from WAL.epoch but not
    // the window: packets of the peer's current epoch recorded before the
    // restart open once more (old epochs stay rejected).
    SfAuth tx, rx;
    assert(sf_auth_init(&tx, psk, sizeof psk, 1, 2, 7, 0));
    assert(sf_auth_init(&rx, psk, sizeof psk, 2, 1, 1, 0));
    uint8_t taped[64];
    size_t taped_len = 0;
    assert(sf_auth_seal(&tx, (const uint8_t *)"t", 1, taped, sizeof taped,
                        &taped_len));
    assert(sf_auth_open(&rx, taped, taped_len, plain, sizeof plain,
                        &plain_len, &advanced) && advanced);
    assert(!sf_auth_open(&rx, taped, taped_len, plain, sizeof plain,
                         &plain_len, &advanced));
    SfAuth restarted;
    assert(sf_auth_init(&restarted, psk, sizeof psk, 2, 1, 2, 7));
    assert(sf_auth_open(&restarted, taped, taped_len, plain, sizeof plain,
                        &plain_len, &advanced) && !advanced);
    assert(!sf_auth_open(&restarted, taped, taped_len, plain, sizeof plain,
                         &plain_len, &advanced));
    assert(sf_auth_init(&restarted, psk, sizeof psk, 2, 1, 2, 8));
    assert(!sf_auth_open(&restarted, taped, taped_len, plain, sizeof plain,
                         &plain_len, &advanced));
    // The nonce counter never wraps: the last value is refused, not reused.
    tx.counter = UINT64_MAX;
    assert(!sf_auth_seal(&tx, (const uint8_t *)"t", 1, taped, sizeof taped,
                         &taped_len));
    // The header carries the counter as two big-endian words; a counter
    // past 2^32 must not lose or shift its high bits.
    tx.counter = UINT64_C(0x123456789);
    assert(sf_auth_seal(&tx, (const uint8_t *)"t", 1, taped, sizeof taped,
                        &taped_len));
    assert(!memcmp(taped + 4, "\x00\x00\x00\x01\x23\x45\x67\x89", 8));
    // Output room is checked to the byte.
    assert(!sf_auth_seal(&tx, (const uint8_t *)"t", 1, taped,
                         1 + SF_AUTH_OVERHEAD - 1, &taped_len));
    assert(sf_auth_seal(&tx, (const uint8_t *)"t", 1, taped,
                        1 + SF_AUTH_OVERHEAD, &taped_len));
    // Each invalid init argument is refused on its own.
    assert(!sf_auth_init(&a, NULL, sizeof psk, 1, 2, 1, 0));
    assert(!sf_auth_init(&a, psk, sizeof psk, 1, 2, 0, 0)); // epoch 0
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
