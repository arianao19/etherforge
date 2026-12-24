#ifndef SEMFS_AUTH_H
#define SEMFS_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Sync stream encryption: ChaCha20, then HMAC-SHA256 cut to 16 bytes.

typedef struct {
    uint32_t h[8];
    uint8_t block[64];
    size_t used;
    uint64_t total;
} SfSha256;

void sf_sha256_init(SfSha256 *s);
void sf_sha256_update(SfSha256 *s, const void *data, size_t len);
void sf_sha256_final(SfSha256 *s, uint8_t out[32]);
void sf_sha256(const void *data, size_t len, uint8_t out[32]);
void sf_hmac_sha256(const uint8_t *key, size_t key_len, const void *msg,
                    size_t len, uint8_t out[32]);
void sf_chacha20(const uint8_t key[32], const uint8_t nonce[12],
                 uint32_t counter, uint8_t *data, size_t len);

enum { SF_AUTH_KEY_MIN = 32, SF_AUTH_TAG = 16 };

// One direction of one connection. The counter is the nonce; it is never
// sent, so a dropped, repeated or reordered frame fails to open.
typedef struct {
    uint8_t enc[32], mac[32];
    uint64_t counter;
} SfAuthKey;

typedef struct {
    SfAuthKey tx, rx;
} SfAuth;

// Keys of one connection. The transcript holds a random nonce from each side,
// so no two connections share a key and nothing recorded opens in another.
bool sf_auth_init(SfAuth *auth, const uint8_t *psk, size_t psk_len,
                  const void *transcript, size_t transcript_len, bool dialer);
// Both work in place. After a failed open the stream is unusable: close it.
bool sf_auth_seal(SfAuthKey *key, uint8_t *data, size_t len,
                  uint8_t tag[SF_AUTH_TAG]);
bool sf_auth_open(SfAuthKey *key, uint8_t *data, size_t len,
                  const uint8_t tag[SF_AUTH_TAG]);
void sf_auth_wipe(void *data, size_t len);

#endif
