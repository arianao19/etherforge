#ifndef WIREBUS_TRANSPORT_H
#define WIREBUS_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WB_WINDOW = 64, WB_HISTORY = 128, WB_MTU = 1200, WB_V2_HEADER = 16,
       WB_BODY = WB_MTU - WB_V2_HEADER, WB_SACK = 4, WB_XOR = 5 };
enum WbResult { WB_WAIT, WB_PLAY, WB_GAP, WB_CLOSED };

typedef struct {
    uint32_t session, period_us, budget_us;
    unsigned group; // 0 disables parity, otherwise 2..8
    bool wifi, retry;
} WbConfig;

typedef struct {
    size_t len;
    uint8_t bytes[WB_MTU];
} WbPacket;

typedef struct {
    uint32_t seq;
    uint16_t len;
    uint8_t bytes[WB_BODY];
} WbData;

typedef struct {
    uint32_t samples[WB_HISTORY];
    unsigned head, count;
} WbHistory;

typedef struct {
    uint32_t base;
    uint16_t lengths, width;
    uint8_t seen;
    bool parity;
    uint8_t bytes[WB_BODY - 2];
} WbGroup;

typedef struct {
    WbData data;
    uint64_t sent;
    unsigned higher;
    bool retried, burst;
} WbPending;

typedef struct {
    WbConfig cfg;
    WbPending pending[WB_WINDOW];
    WbGroup block;
    WbHistory rtt;
    uint32_t last, rtt_us, last_hole;
    unsigned credit;
} WbTx;

typedef struct {
    WbConfig cfg;
    WbData slots[WB_WINDOW];
    WbGroup blocks[WB_WINDOW / 2 + 1];
    WbHistory variation;
    uint64_t mask, due, last_us, ack_due, sample_us, sampled;
    uint64_t resync_after, late_us, resume_us;
    uint64_t ahead_us, batch_us, batch_from_us;
    uint32_t late_seq, resyncs, ahead_seq, batch_seq;
    unsigned late_run, ahead_run;
    bool batched; // this arrival in the batch of the one before
    uint32_t next, highest, target_us, scheduled_us, sample_seq;
    unsigned pending;
    uint32_t duplicates, late, invalid, outside, recovered, gaps;
} WbRx;

// One owner per direction. All timestamps are nondecreasing local microseconds.
bool wb_init(WbTx *tx, WbRx *rx, WbConfig cfg);
bool wb_send(WbTx *tx, uint64_t now, const void *data, size_t len,
             WbPacket *packet, WbPacket *parity);
bool wb_ack(WbTx *tx, uint64_t now, const void *wire, size_t len);
bool wb_retry(WbTx *tx, uint64_t now, WbPacket *packet);
bool wb_receive(WbRx *rx, uint64_t now, const void *wire, size_t len);
bool wb_sack(WbRx *rx, uint64_t now, WbPacket *packet);
enum WbResult wb_play(WbRx *rx, uint64_t now, WbData *out);

#endif
