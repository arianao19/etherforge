#define _POSIX_C_SOURCE 200809L
#include "sync.h"

#include <string.h>

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) << 32 | get32(p + 4);
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)(value >> 32));
    put32(p + 4, (uint32_t)value);
}

void sf_sync_rx_init(SfSyncRx *rx)
{
    if (rx)
        memset(rx, 0, sizeof *rx);
}

bool sf_sync_pack_fragment(uint64_t seq, const uint8_t *record, size_t len,
                           uint16_t frag_index, uint8_t *payload,
                           size_t capacity, size_t *payload_len)
{
    if (!seq || !record || !payload || !payload_len || len < SF_WAL_HEADER ||
        len > SF_WAL_RECORD_MAX ||
        !sf_wal_parse_record(record, len, NULL, NULL, NULL, NULL, NULL,
                             NULL) ||
        get64(record + 8) != seq)
        return false;
    uint16_t frag_count =
        (uint16_t)((len + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK);
    if (frag_index >= frag_count)
        return false;
    size_t offset = (size_t)frag_index * SF_SYNC_CHUNK;
    size_t chunk = len - offset;
    if (chunk > SF_SYNC_CHUNK)
        chunk = SF_SYNC_CHUNK;
    if (capacity < SF_SYNC_HEADER + chunk)
        return false;
    payload[0] = 'S';
    payload[1] = 'S';
    payload[2] = 1;
    payload[3] = 0;
    put64(payload + 4, seq);
    put32(payload + 12, (uint32_t)len);
    put16(payload + 16, frag_index);
    put16(payload + 18, frag_count);
    memcpy(payload + SF_SYNC_HEADER, record + offset, chunk);
    *payload_len = SF_SYNC_HEADER + chunk;
    return true;
}

bool sf_sync_send_record(uint64_t seq, const uint8_t *record, size_t len,
                         SfSyncEmit emit, void *ctx)
{
    if (!seq || !record || !emit || len < SF_WAL_HEADER ||
        len > SF_WAL_RECORD_MAX)
        return false;
    uint16_t frag_count =
        (uint16_t)((len + SF_SYNC_CHUNK - 1) / SF_SYNC_CHUNK);
    uint8_t payload[SF_SYNC_HEADER + SF_SYNC_CHUNK];
    for (uint16_t i = 0; i < frag_count; i++) {
        size_t payload_len = 0;
        if (!sf_sync_pack_fragment(seq, record, len, i, payload,
                                   sizeof payload, &payload_len) ||
            !emit(ctx, payload, payload_len))
            return false;
    }
    return true;
}

bool sf_sync_send_wal(SfWal *wal, uint64_t from_seq, SfSyncEmit emit,
                      void *ctx, uint64_t *through_seq)
{
    if (!wal || !from_seq || !emit || !through_seq)
        return false;
    uint64_t seq = from_seq;
    *through_seq = from_seq - 1;
    static uint8_t record[SF_WAL_RECORD_MAX]; // single-threaded callers
    while (true) {
        size_t len = 0;
        if (!sf_wal_read(wal, seq, record, sizeof record, &len))
            break;
        if (!sf_sync_send_record(seq, record, len, emit, ctx))
            return false;
        *through_seq = seq;
        if (seq == UINT64_MAX)
            break;
        seq++;
    }
    return true;
}

bool sf_sync_encode_resend(uint64_t seq, uint8_t *payload, size_t capacity,
                           size_t *payload_len)
{
    if (!seq || !payload || !payload_len || capacity < SF_SYNC_RESEND_LEN)
        return false;
    payload[0] = 'S';
    payload[1] = 'R';
    payload[2] = 1;
    put64(payload + 3, seq);
    *payload_len = SF_SYNC_RESEND_LEN;
    return true;
}

bool sf_sync_decode_resend(const uint8_t *payload, size_t len, uint64_t *seq)
{
    if (!payload || !seq || len != SF_SYNC_RESEND_LEN ||
        payload[0] != 'S' || payload[1] != 'R' || payload[2] != 1)
        return false;
    uint64_t requested = get64(payload + 3);
    if (!requested)
        return false;
    *seq = requested;
    return true;
}

// Ask for one fragment of a split record instead of restarting the record at
// fragment 0; a long record on a lossy path would otherwise need many whole
// retries to get a single lost chunk through.
bool sf_sync_encode_frag_resend(uint64_t seq, uint16_t frag_index,
                                uint8_t *payload, size_t capacity,
                                size_t *payload_len)
{
    if (!seq || !payload || !payload_len ||
        capacity < SF_SYNC_FRAG_RESEND_LEN)
        return false;
    payload[0] = 'S';
    payload[1] = 'F';
    payload[2] = 1;
    put64(payload + 3, seq);
    put16(payload + 11, frag_index);
    *payload_len = SF_SYNC_FRAG_RESEND_LEN;
    return true;
}

bool sf_sync_decode_frag_resend(const uint8_t *payload, size_t len,
                                uint64_t *seq, uint16_t *frag_index)
{
    if (!payload || !seq || !frag_index || len != SF_SYNC_FRAG_RESEND_LEN ||
        payload[0] != 'S' || payload[1] != 'F' || payload[2] != 1)
        return false;
    uint64_t requested = get64(payload + 3);
    if (!requested)
        return false;
    *seq = requested;
    *frag_index = get16(payload + 11);
    return true;
}

static enum SfSyncResult apply_record(SfSyncRx *rx, SfWal *wal,
                                      SfIndex *index, uint64_t *seq_out)
{
    uint64_t seq = 0;
    rx->active = false;
    if (!sf_wal_parse_record(rx->record, rx->total, NULL, &seq, NULL, NULL,
                             NULL, NULL) ||
        seq != rx->seq) {
        rx->unparseable = true;
        rx->unparseable_version = rx->total >= 5 ? rx->record[4] : 0;
        return SF_SYNC_INVALID;
    }
    if (seq_out)
        *seq_out = seq;
    if (seq <= rx->agreed)
        return SF_SYNC_DUPLICATE;
    if (seq > rx->agreed + 1)
        return SF_SYNC_GAP;
    enum SfIndexRemote merged =
        sf_index_commit_remote(index, wal, rx->record, rx->total);
    if (merged == SF_INDEX_REMOTE_REJECTED)
        return SF_SYNC_INVALID;
    rx->agreed = seq;
    return merged == SF_INDEX_REMOTE_APPLIED ? SF_SYNC_OK : SF_SYNC_DUPLICATE;
}

static enum SfSyncResult apply_frame(SfSyncRx *rx, SfWal *wal, SfIndex *index,
                                     const uint8_t *payload, size_t len,
                                     uint64_t *seq_out)
{
    if (len < SF_SYNC_HEADER ||
        payload[0] != 'S' || payload[1] != 'S' || payload[2] != 1 ||
        payload[3] != 0)
        return SF_SYNC_INVALID;
    uint64_t seq = get64(payload + 4);
    uint32_t total = get32(payload + 12);
    uint16_t frag_index = get16(payload + 16);
    uint16_t frag_count = get16(payload + 18);
    size_t chunk = len - SF_SYNC_HEADER;
    if (!seq || total < SF_WAL_HEADER || total > SF_WAL_RECORD_MAX ||
        !frag_count || frag_count > SF_SYNC_FRAGS_MAX ||
        frag_index >= frag_count)
        return SF_SYNC_INVALID;
    size_t expected = (size_t)frag_index * SF_SYNC_CHUNK < total
                          ? total - (size_t)frag_index * SF_SYNC_CHUNK
                          : 0;
    if (expected > SF_SYNC_CHUNK)
        expected = SF_SYNC_CHUNK;
    if (!chunk || chunk != expected)
        return SF_SYNC_INVALID;
    if (!frag_index) {
        if (rx->active && rx->seq != seq)
            return SF_SYNC_FRAG_GAP; // finish the older record first
        // A split record past the next one is a gap. Never reassemble it: a
        // partial future record would make every in-order frame look out of
        // order. A whole future record below goes through apply_record, which
        // reports the gap and sets its seq.
        if (frag_count > 1 && seq > rx->agreed + 1)
            return SF_SYNC_GAP;
        if (total > sizeof rx->record)
            return SF_SYNC_INVALID;
        rx->active = true;
        rx->seq = seq;
        rx->total = total;
        rx->received = 0;
        rx->frag_count = frag_count;
        rx->next_frag = 0;
    } else if (!rx->active) {
        // The first fragment is missing, but later ones name the record.
        if (seq != rx->agreed + 1)
            return SF_SYNC_INVALID;
        rx->active = true;
        rx->seq = seq;
        rx->total = total;
        rx->received = 0;
        rx->frag_count = frag_count;
        rx->next_frag = 0;
        return SF_SYNC_FRAG_GAP;
    } else if (rx->seq != seq || rx->total != total ||
               rx->frag_count != frag_count) {
        return seq > rx->seq ? SF_SYNC_FRAG_GAP : SF_SYNC_INVALID;
    } else if (rx->next_frag != frag_index) {
        return frag_index > rx->next_frag ? SF_SYNC_FRAG_GAP : SF_SYNC_INVALID;
    }
    if (chunk > rx->total - rx->received)
        return SF_SYNC_INVALID;
    memcpy(rx->record + rx->received, payload + SF_SYNC_HEADER, chunk);
    rx->received += (uint32_t)chunk;
    rx->next_frag++;
    if (rx->received < rx->total)
        return SF_SYNC_INCOMPLETE;
    if (rx->next_frag != rx->frag_count)
        return SF_SYNC_INVALID;
    return apply_record(rx, wal, index, seq_out);
}

// A payload holds one fragment of a large record, or several whole records
// back to back (each a one-fragment frame), so small records do not cost a
// 2.5 ms slot each. Stops at the first frame that is not merged or a duplicate.
enum SfSyncResult sf_sync_rx_apply(SfSyncRx *rx, SfWal *wal, SfIndex *index,
                                  const uint8_t *payload, size_t len,
                                  uint64_t *seq_out)
{
    if (!rx || !wal || !index || !payload)
        return SF_SYNC_INVALID;
    rx->unparseable = false;
    rx->unparseable_version = 0;
    enum SfSyncResult result = SF_SYNC_INVALID;
    bool merged = false;
    size_t at = 0;
    do {
        size_t frame = len - at;
        if (frame >= SF_SYNC_HEADER && get16(payload + at + 18) == 1 &&
            get32(payload + at + 12) < frame - SF_SYNC_HEADER)
            frame = SF_SYNC_HEADER + get32(payload + at + 12);
        else if (at && (frame < SF_SYNC_HEADER || get16(payload + at + 18) != 1))
            return SF_SYNC_INVALID; // only whole records are packed
        result = apply_frame(rx, wal, index, payload + at, frame, seq_out);
        merged |= result == SF_SYNC_OK;
        at += frame;
    } while (at < len &&
             (result == SF_SYNC_OK || result == SF_SYNC_DUPLICATE));
    return merged && result == SF_SYNC_DUPLICATE ? SF_SYNC_OK : result;
}
