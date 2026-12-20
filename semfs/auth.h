#ifndef SEMFS_AUTH_H
#define SEMFS_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Sync packet protection: ChaCha20 then HMAC-SHA256 (encrypt-then-MAC).
// Wire: epoch[4] counter[8] ciphertext[n] tag[16], all big-endian.
enum { SF_AUTH_KEY_MIN = 32, SF_AUTH_TAG = 16, SF_AUTH_OVERHEAD = 28 };

typedef struct {
    uint8_t enc[32], mac[32];
} SfAuthKeys;

typedef struct {
    SfAuthKeys out, in;      // per direction, from PSK + (sender, receiver) ids
    uint32_t epoch;          // ours, bumped and persisted at every start
    uint32_t peer_epoch;     // highest authentic peer epoch; lower ones are replays
    uint64_t counter;        // per-packet nonce within our epoch
    uint64_t peer_max;       // highest peer counter seen in peer_epoch
    uint64_t window;         // bit i: peer_max - i seen (0: nothing yet)
} SfAuth;

typedef struct {
    uint32_t h[8];
    uint8_t block[64];
    size_t used;
    uint64_t total;
} SfSha256;
void sf_sha256_init(SfSha256 *state);
void sf_sha256_update(SfSha256 *state, const void *data, size_t len);
void sf_sha256_final(SfSha256 *state, uint8_t out[32]);
void sf_sha256(const void *data, size_t len, uint8_t out[32]);
void sf_hmac_sha256(const uint8_t *key, size_t key_len, const void *msg,
                    size_t len, uint8_t out[32]);
void sf_chacha20(const uint8_t key[32], const uint8_t nonce[12],
                 uint32_t counter, uint8_t *data, size_t len);

bool sf_auth_init(SfAuth *auth, const uint8_t *psk, size_t psk_len,
                  uint32_t session, uint32_t peer_session, uint32_t epoch,
                  uint32_t peer_epoch);
bool sf_auth_seal(SfAuth *auth, const uint8_t *in, size_t len, uint8_t *out,
                  size_t capacity, size_t *out_len);
// Same, with keys of another channel (0 is the UDP one): each channel has its
// own counter, so distinct keys keep every (key, nonce) pair unique.
bool sf_auth_init_channel(SfAuth *auth, const uint8_t *psk, size_t psk_len,
                          uint32_t session, uint32_t peer_session,
                          uint32_t epoch, uint32_t peer_epoch, uint8_t channel);
// False for forged, malformed or old-epoch packets; *advanced when the peer restarted.
bool sf_auth_open(SfAuth *auth, const uint8_t *in, size_t len, uint8_t *out,
                  size_t capacity, size_t *out_len, bool *advanced);

#endif
