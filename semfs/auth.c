#include "auth.h"

#include <string.h>

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr(uint32_t x, unsigned n)
{
    return x >> n | x << (32 - n);
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

typedef struct {
    uint32_t h[8];
    uint8_t block[64];
    size_t used;
    uint64_t total;
} Sha256;

static void sha_compress(Sha256 *s, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) +
                      ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha_init(Sha256 *s)
{
    static const uint32_t iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memcpy(s->h, iv, sizeof iv);
    s->used = 0;
    s->total = 0;
}

static void sha_update(Sha256 *s, const void *data, size_t len)
{
    const uint8_t *p = data;
    s->total += len;
    while (len) {
        size_t take = 64 - s->used < len ? 64 - s->used : len;
        memcpy(s->block + s->used, p, take);
        s->used += take;
        p += take;
        len -= take;
        if (s->used == 64) {
            sha_compress(s, s->block);
            s->used = 0;
        }
    }
}

static void sha_final(Sha256 *s, uint8_t out[32])
{
    uint64_t bits = s->total * 8;
    s->block[s->used++] = 0x80; // used < 64 here: update compresses full blocks
    if (s->used > 56) {
        memset(s->block + s->used, 0, 64 - s->used);
        sha_compress(s, s->block);
        s->used = 0;
    }
    memset(s->block + s->used, 0, 56 - s->used);
    put_be32(s->block + 56, (uint32_t)(bits >> 32));
    put_be32(s->block + 60, (uint32_t)bits);
    sha_compress(s, s->block);
    for (int i = 0; i < 8; i++)
        put_be32(out + 4 * i, s->h[i]);
}

void sf_sha256(const void *data, size_t len, uint8_t out[32])
{
    Sha256 s;
    sha_init(&s);
    sha_update(&s, data, len);
    sha_final(&s, out);
}

void sf_hmac_sha256(const uint8_t *key, size_t key_len, const void *msg,
                    size_t len, uint8_t out[32])
{
    uint8_t block[64] = {0}, pad[64], inner[32];
    if (key_len > 64)
        sf_sha256(key, key_len, block);
    else if (key_len)
        memcpy(block, key, key_len);
    Sha256 s;
    for (int i = 0; i < 64; i++)
        pad[i] = block[i] ^ 0x36;
    sha_init(&s);
    sha_update(&s, pad, 64);
    sha_update(&s, msg, len);
    sha_final(&s, inner);
    for (int i = 0; i < 64; i++)
        pad[i] = block[i] ^ 0x5c;
    sha_init(&s);
    sha_update(&s, pad, 64);
    sha_update(&s, inner, 32);
    sha_final(&s, out);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint32_t rotl(uint32_t x, unsigned n)
{
    return x << n | x >> (32 - n);
}

#define QR(a, b, c, d)                                                         \
    (a += b, d = rotl(d ^ a, 16), c += d, b = rotl(b ^ c, 12), a += b,         \
     d = rotl(d ^ a, 8), c += d, b = rotl(b ^ c, 7))

// RFC 8439 ChaCha20; XORs the keystream into data in place.
void sf_chacha20(const uint8_t key[32], const uint8_t nonce[12],
                 uint32_t counter, uint8_t *data, size_t len)
{
    uint32_t state[16] = {0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u};
    for (int i = 0; i < 8; i++)
        state[4 + i] = le32(key + 4 * i);
    for (int i = 0; i < 3; i++)
        state[13 + i] = le32(nonce + 4 * i);
    while (len) {
        uint32_t x[16];
        state[12] = counter++;
        memcpy(x, state, sizeof x);
        for (int i = 0; i < 10; i++) {
            QR(x[0], x[4], x[8], x[12]);
            QR(x[1], x[5], x[9], x[13]);
            QR(x[2], x[6], x[10], x[14]);
            QR(x[3], x[7], x[11], x[15]);
            QR(x[0], x[5], x[10], x[15]);
            QR(x[1], x[6], x[11], x[12]);
            QR(x[2], x[7], x[8], x[13]);
            QR(x[3], x[4], x[9], x[14]);
        }
        uint8_t stream[64];
        for (int i = 0; i < 16; i++) {
            uint32_t v = x[i] + state[i];
            stream[4 * i] = (uint8_t)v;
            stream[4 * i + 1] = (uint8_t)(v >> 8);
            stream[4 * i + 2] = (uint8_t)(v >> 16);
            stream[4 * i + 3] = (uint8_t)(v >> 24);
        }
        size_t take = len < 64 ? len : 64;
        for (size_t i = 0; i < take; i++)
            data[i] ^= stream[i];
        data += take;
        len -= take;
    }
}

// Keys per (sender, receiver) pair: one node talking to several peers under
// one PSK, one epoch and counters that all start at 0 must never reuse a
// ChaCha20 key/nonce, and a packet sealed for one peer must fail at another.
static void derive(const uint8_t *psk, size_t psk_len, uint32_t sender,
                   uint32_t receiver, uint8_t channel, SfAuthKeys *keys)
{
    uint8_t label[12] = {'s', 'f', 'e', channel};
    put_be32(label + 4, sender);
    put_be32(label + 8, receiver);
    sf_hmac_sha256(psk, psk_len, label, sizeof label, keys->enc);
    label[2] = 'm';
    sf_hmac_sha256(psk, psk_len, label, sizeof label, keys->mac);
}

bool sf_auth_init(SfAuth *auth, const uint8_t *psk, size_t psk_len,
                  uint32_t session, uint32_t peer_session, uint32_t epoch,
                  uint32_t peer_epoch)
{
    return sf_auth_init_channel(auth, psk, psk_len, session, peer_session,
                                epoch, peer_epoch, 0);
}

bool sf_auth_init_channel(SfAuth *auth, const uint8_t *psk, size_t psk_len,
                          uint32_t session, uint32_t peer_session,
                          uint32_t epoch, uint32_t peer_epoch, uint8_t channel)
{
    if (!auth || !psk || psk_len < SF_AUTH_KEY_MIN || session == peer_session ||
        !epoch)
        return false;
    memset(auth, 0, sizeof *auth);
    derive(psk, psk_len, session, peer_session, channel, &auth->out);
    derive(psk, psk_len, peer_session, session, channel, &auth->in);
    auth->epoch = epoch;
    auth->peer_epoch = peer_epoch;
    return true;
}

bool sf_auth_seal(SfAuth *auth, const uint8_t *in, size_t len, uint8_t *out,
                  size_t capacity, size_t *out_len)
{
    if (!auth || (len && !in) || !out || !out_len ||
        capacity < SF_AUTH_OVERHEAD || len > capacity - SF_AUTH_OVERHEAD ||
        auth->counter == UINT64_MAX)
        return false;
    uint64_t counter = auth->counter++;
    put_be32(out, auth->epoch);
    put_be32(out + 4, (uint32_t)(counter >> 32));
    put_be32(out + 8, (uint32_t)counter);
    uint8_t nonce[12], tag[32];
    memcpy(nonce, out, 12);
    if (len)
        memmove(out + 12, in, len);
    sf_chacha20(auth->out.enc, nonce, 0, out + 12, len);
    sf_hmac_sha256(auth->out.mac, 32, out, 12 + len, tag);
    memcpy(out + 12 + len, tag, SF_AUTH_TAG);
    *out_len = len + SF_AUTH_OVERHEAD;
    return true;
}

bool sf_auth_open(SfAuth *auth, const uint8_t *in, size_t len, uint8_t *out,
                  size_t capacity, size_t *out_len, bool *advanced)
{
    if (!auth || !in || !out || !out_len || !advanced ||
        len < SF_AUTH_OVERHEAD || len - SF_AUTH_OVERHEAD > capacity)
        return false;
    *advanced = false;
    size_t body = len - SF_AUTH_OVERHEAD;
    uint8_t tag[32], diff = 0;
    sf_hmac_sha256(auth->in.mac, 32, in, 12 + body, tag);
    for (int i = 0; i < SF_AUTH_TAG; i++)
        diff |= (uint8_t)(tag[i] ^ in[12 + body + i]);
    uint32_t epoch = be32(in);
    uint64_t counter = (uint64_t)be32(in + 4) << 32 | be32(in + 8);
    if (diff || epoch < auth->peer_epoch || !epoch)
        return false;
    // Anti-replay inside an epoch: 64-packet sliding window (RFC 4303 3.4.3).
    if (epoch > auth->peer_epoch) {
        auth->peer_epoch = epoch;
        auth->peer_max = counter;
        auth->window = 1;
        *advanced = true;
    } else if (!auth->window || counter > auth->peer_max) {
        uint64_t shift = auth->window ? counter - auth->peer_max : 64;
        auth->window = (shift >= 64 ? 0 : auth->window << shift) | 1;
        auth->peer_max = counter;
    } else {
        uint64_t age = auth->peer_max - counter;
        uint64_t bit = age < 64 ? UINT64_C(1) << age : 0;
        if (!bit || (auth->window & bit))
            return false; // too old, or seen
        auth->window |= bit;
    }
    uint8_t nonce[12];
    memcpy(nonce, in, 12); // in may alias out
    if (body)
        memmove(out, in + 12, body);
    sf_chacha20(auth->in.enc, nonce, 0, out, body);
    *out_len = body;
    return true;
}
