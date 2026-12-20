#ifndef SEMFS_SYNC_H
#define SEMFS_SYNC_H

#include "index.h"
#include "wal.h"

enum {
    SF_SYNC_HEADER = 20,
    SF_SYNC_CHUNK = 1000,
    SF_SYNC_FRAGS_MAX = (SF_WAL_RECORD_MAX + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK,
    SF_SYNC_RESEND_LEN = 11,
    SF_SYNC_FRAG_RESEND_LEN = 13
};

enum SfSyncResult {
    SF_SYNC_OK = 0,
    SF_SYNC_INCOMPLETE = 1,
    SF_SYNC_DUPLICATE = 2,
    SF_SYNC_GAP = 3,
    SF_SYNC_INVALID = 4,
    SF_SYNC_FRAG_GAP = 5
};

typedef bool (*SfSyncEmit)(void *ctx, const uint8_t *payload, size_t len);

typedef struct {
    uint8_t record[SF_WAL_RECORD_MAX];
    uint64_t seq;
    uint32_t total, received;
    uint16_t frag_count, next_frag;
    bool active;
    // Peer's local records 1..agreed are merged here. Only agreed + 1 is ever
    // merged, so each link replays the peer's log in order (Bayou
    // anti-entropy); dedup across links is by dot in the index.
    uint64_t agreed;
    // A complete record failed to parse (not a bad fragment or sequence).
    bool unparseable;
    uint8_t unparseable_version;
} SfSyncRx;

void sf_sync_rx_init(SfSyncRx *rx);
enum SfSyncResult sf_sync_rx_apply(SfSyncRx *rx, SfWal *wal, SfIndex *index,
                                  const uint8_t *payload, size_t len,
                                  uint64_t *seq_out);
bool sf_sync_pack_fragment(uint64_t seq, const uint8_t *record, size_t len,
                           uint16_t frag_index, uint8_t *payload,
                           size_t capacity, size_t *payload_len);
bool sf_sync_send_record(uint64_t seq, const uint8_t *record, size_t len,
                         SfSyncEmit emit, void *ctx);
bool sf_sync_send_wal(SfWal *wal, uint64_t from_seq, SfSyncEmit emit,
                      void *ctx, uint64_t *through_seq);
bool sf_sync_encode_resend(uint64_t seq, uint8_t *payload, size_t capacity,
                           size_t *payload_len);
bool sf_sync_decode_resend(const uint8_t *payload, size_t len, uint64_t *seq);
bool sf_sync_encode_frag_resend(uint64_t seq, uint16_t frag_index,
                                uint8_t *payload, size_t capacity,
                                size_t *payload_len);
bool sf_sync_decode_frag_resend(const uint8_t *payload, size_t len,
                                uint64_t *seq, uint16_t *frag_index);

#endif
