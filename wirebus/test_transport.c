#include "transport.h"
#include "frame.h"
#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <string.h>

static WbTx tx;
static WbRx rx;
static WbPacket data[8], parity, ack, retry;
static WbData out;
static const WbConfig lan = {0x01020304, 2500, 50000, 0, false, true};
static const uint8_t payload[8][2] = {{1, 2}, {3}, {4, 5}, {6}, {7}, {8}, {9}, {10}};

static void batch(unsigned group, unsigned count)
{
    WbConfig cfg = lan;
    cfg.group = group;
    assert(wb_init(&tx, &rx, cfg));
    for (unsigned i = 0; i < count; i++)
        assert(wb_send(&tx, i * 2500, payload[i], 2 - i % 2, &data[i], &parity));
}

static bool receive(unsigned index, uint64_t now)
{
    return wb_receive(&rx, now, data[index].bytes, data[index].len);
}

static void expect(unsigned i, uint64_t now)
{
    assert(wb_play(&rx, now, &out) == WB_PLAY);
    assert(out.seq == i + 1 && out.len == 2 - i % 2);
    assert(!memcmp(out.bytes, payload[i], out.len));
    assert(wb_play(&rx, now, &out) == WB_WAIT);
}

static void test_order(void)
{
    batch(0, 4);
    assert(receive(0, 1000) && !wb_sack(&rx, 2999, &ack));
    assert(wb_sack(&rx, 3000, &ack));
    assert(receive(2, 4000) && wb_sack(&rx, 4000, &ack));
    assert(rx.mask == 2 && rx.highest == 3);
    assert(receive(1, 4500) && rx.mask == 3);
    assert(!receive(1, 4510) && rx.duplicates == 1);
    assert(wb_play(&rx, 4999, &out) == WB_WAIT);
    for (unsigned i = 0; i < 3; i++)
        expect(i, 5000 + i * 2500);
    assert(wb_play(&rx, 12500, &out) == WB_GAP && out.seq == 4 && !out.len);
    assert(!receive(3, 12501) && rx.late == 1);
    assert(wb_play(&rx, 1004500, &out) == WB_CLOSED);
    assert(!receive(3, 1004501));
}

static void test_sack(void)
{
    batch(0, 0);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 0, payload[i], 2 - i % 2, &data[i], NULL));
    assert(receive(0, 500) && receive(2, 550));
    assert(wb_sack(&rx, 550, &ack) && wb_ack(&tx, 600, ack.bytes, ack.len));
    assert(wb_ack(&tx, 601, ack.bytes, ack.len) && !wb_retry(&tx, 602, &retry));
    assert(receive(3, 700) && wb_sack(&rx, 2700, &ack));
    const uint8_t expected[24] = {'W', 'B', 2, 4, [11]=4, 1, 2, 3, 4, [23]=5};
    assert(ack.len == sizeof expected && !memcmp(ack.bytes, expected, ack.len));
    assert(wb_ack(&tx, 2800, ack.bytes, ack.len) && tx.pending[2].higher == 2);
    assert(wb_retry(&tx, 2801, &retry) && retry.len == data[1].len);
    assert(!memcmp(retry.bytes, data[1].bytes, retry.len));
    assert(wb_receive(&rx, 3000, retry.bytes, retry.len) && rx.mask == 7);
    assert(wb_sack(&rx, 3000, &ack) && wb_ack(&tx, 3500, ack.bytes, ack.len));
    assert(!tx.pending[2].data.seq && tx.rtt.count == 3);
    for (unsigned i = 0; i < 4; i++)
        expect(i, 4500 + i * 2500);
}

static void test_rto(void)
{
    batch(0, 0);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 0, "x", 1, data, NULL));
    assert(!wb_retry(&tx, 4999, &retry));
    assert(wb_retry(&tx, 5000, &retry) && wb_get32(retry.bytes + 4) == 1);
    assert(!wb_retry(&tx, 5001, &retry));
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 5001, "x", 1, data, NULL));
    assert(wb_retry(&tx, 5002, &retry) && wb_get32(retry.bytes + 4) == 2);
    batch(0, 0);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 0, "x", 1, data, NULL));
    assert(!wb_retry(&tx, 47000, &retry));
    assert(!wb_retry(&tx, 50000, &retry) && !tx.pending[4].data.seq);
}

static void test_xor(unsigned group, unsigned lost, bool parity_first)
{
    batch(group, group);
    if (parity_first)
        assert(wb_receive(&rx, 0, parity.bytes, parity.len));
    for (unsigned i = 0; i < group; i++)
        if (i != lost)
            assert(receive(i, 0));
    if (!parity_first)
        assert(wb_receive(&rx, 0, parity.bytes, parity.len));
    assert(rx.recovered == 1 && rx.highest == group);
    assert(rx.mask == (1u << (group - 1)) - 1);
    assert(!receive(lost, 0) && !wb_receive(&rx, 0, parity.bytes, parity.len));
    uint64_t due = rx.due;
    for (unsigned i = 0; i < group; i++)
        expect(i, due + i * 2500);
}

static void test_parity(void)
{
    batch(4, 4);
    const uint8_t expected[] = {'W','B',2,5, 0,0,0,1, 0,0,0,0, 1,2,3,4, 0,0,0,7};
    assert(parity.len == sizeof expected && !memcmp(parity.bytes, expected, sizeof expected));
    assert(receive(0, 0) && receive(3, 0));
    assert(wb_receive(&rx, 0, parity.bytes, parity.len) && !rx.recovered);
    expect(0, 4000);
    assert(wb_play(&rx, 6500, &out) == WB_GAP);
    assert(wb_play(&rx, 9000, &out) == WB_GAP && rx.gaps == 2);
    expect(3, 11500);
    for (unsigned k = 2; k <= 8; k++)
        for (unsigned lost = 0; lost < k; lost++) {
            test_xor(k, lost, true);
            test_xor(k, lost, false);
        }
}

static void test_invalid(void)
{
    batch(4, 4);
    assert(!wb_receive(&rx, 0, NULL, 0));
    assert(!wb_receive(&rx, 0, parity.bytes, 18));
    parity.bytes[7] = 2;
    assert(!wb_receive(&rx, 0, parity.bytes, parity.len));
    data[0].bytes[12]++;
    assert(!receive(0, 0));
    data[0].bytes[12]--;
    data[0].bytes[2] = 1;
    assert(!receive(0, 0) && !rx.next);
    assert(receive(1, 1) && wb_sack(&rx, 1, &ack));
    ack.bytes[23] = 2;
    assert(!wb_ack(&tx, 8000, ack.bytes, ack.len));
    ack.bytes[11] = 5;
    assert(!wb_ack(&tx, 8000, ack.bytes, ack.len) && !tx.rtt.count);
}

static void test_window(void)
{
    batch(0, 1);
    assert(receive(0, 0));
    wb_put32(data[0].bytes + 4, 65);
    assert(!receive(0, 0) && rx.outside == 1);
    expect(0, 4000);
    assert(receive(0, 4000) && rx.mask == (UINT64_C(1) << 63));
    assert(wb_sack(&rx, 4000, &ack) && ack.bytes[16] == 128);
    wb_put32(data[0].bytes + 4, UINT32_MAX);
    assert(!receive(0, 4000));
    batch(0, 0);
    tx.last = UINT32_MAX - 1;
    assert(wb_send(&tx, 0, "x", 1, data, NULL));
    assert(!wb_send(&tx, 1, "y", 1, data, NULL));
    assert(receive(0, 1) && wb_play(&rx, 4001, &out) == WB_PLAY);
    assert(out.seq == UINT32_MAX && wb_play(&rx, 4002, &out) == WB_CLOSED);
}

static void test_reuse(void)
{
    batch(0, 1);
    assert(receive(0, 0) && wb_sack(&rx, 2000, &ack));
    for (unsigned i = 1; i < WB_WINDOW; i++)
        assert(wb_send(&tx, 0, "x", 1, data, NULL));
    assert(!wb_send(&tx, 1, "y", 1, data, NULL) && tx.last == 64);
    assert(wb_send(&tx, 50000, "y", 1, data, NULL));
    assert(wb_ack(&tx, 50001, ack.bytes, ack.len));
    assert(tx.pending[1].data.seq == 65);
}

static void test_jitter(uint32_t budget, uint32_t target)
{
    WbConfig cfg = {1, 2500, budget, 0, true, false};
    assert(wb_init(&tx, &rx, cfg));
    uint32_t played = 0;
    for (unsigned i = 0; i <= 256; i++) {
        uint64_t sent = i * 2500;
        uint64_t now = i >= 16 && sent < 161212 ? 161212 : sent;
        while (rx.next && rx.due <= now) {
            enum WbResult r = wb_play(&rx, now, &out);
            played++;
            assert((r == WB_PLAY || r == WB_GAP) && out.seq == played);
        }
        assert(wb_send(&tx, sent, "x", 1, data, NULL));
        bool ok = receive(0, now);
        if (i == 16) {
            assert(!ok && rx.late == 1 && rx.gaps > 0);
            assert(rx.target_us == target);
        }
        if (i == 128)
            assert(rx.target_us == target - 1000);
    }
    assert(rx.target_us == target - 2000 && rx.variation.count == 128);
    assert(!wb_retry(&tx, 800000, &retry));
}

static void test_rtt(void)
{
    batch(0, 0);
    for (unsigned i = 0; i < 16; i++) {
        uint64_t t = i * 2500;
        assert(wb_send(&tx, t, "x", 1, data, NULL));
        assert(receive(0, t + 500));
        if (i % 2)
            assert(wb_sack(&rx, t + 500, &ack) && wb_ack(&tx, t + 1500, ack.bytes, ack.len));
        if (i)
            assert(wb_play(&rx, t + 2000, &out) == WB_PLAY);
    }
    assert(tx.rtt_us == 4000);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 40000, "x", 1, data, NULL));
    assert(!wb_retry(&tx, 45999, &retry));
    assert(wb_retry(&tx, 46000, &retry));
}

static void test_sizes(void)
{
    uint8_t body[WB_BODY] = {0};
    batch(0, 0);
    assert(wb_send(&tx, 0, body, WB_BODY, data, NULL) && data->len == WB_MTU);
    assert(!wb_send(&tx, 0, body, WB_BODY + 1, data, NULL));
    batch(2, 0);
    assert(!wb_send(&tx, 0, body, WB_BODY - 1, data, &parity));
    assert(wb_send(&tx, 0, body, WB_BODY - 2, data, &parity) && !parity.len);
    assert(wb_send(&tx, 0, body, 1, data + 1, &parity) && parity.len == WB_MTU);
    assert(receive(1, 0));
    assert(wb_receive(&rx, 0, parity.bytes, parity.len));
    assert(wb_play(&rx, rx.due, &out) == WB_PLAY && out.len == WB_BODY - 2);
    assert(!memcmp(out.bytes, body, out.len));
}

static void test_bad_parity(void)
{
    batch(4, 4);
    assert(receive(0, 0) && receive(1, 0) && receive(3, 0));
    parity.bytes[17] = 2;
    assert(!wb_receive(&rx, 0, parity.bytes, parity.len));
    assert(!rx.recovered && rx.invalid == 1);
    parity.bytes[17] = 0;
    assert(wb_receive(&rx, 0, parity.bytes, parity.len) && rx.recovered == 1);
}

static void test_config(void)
{
    WbConfig c = lan;
    c.session = 0;
    assert(!wb_init(&tx, &rx, c));
    // A budget longer than the TX ring covers would stall the sender.
    c = lan;
    c.budget_us = WB_WINDOW * c.period_us;
    assert(wb_init(&tx, &rx, c));
    c.budget_us++;
    assert(!wb_init(&tx, &rx, c));
    c = lan;
    c.group = 9;
    assert(!wb_init(&tx, &rx, c));
    c.group = 4;
    c.budget_us = 8500;
    assert(!wb_init(&tx, &rx, c));
    c.budget_us++;
    assert(wb_init(&tx, &rx, c));
    assert(!wb_send(&tx, 0, "x", 1, data, NULL));
    assert(!wb_send(&tx, 0, "x", 1, data, data));
    assert(tx.last == 0);
}

// Half-millisecond ticks. Separate queues keep simultaneous DATA, XOR and ACK intact.
enum { FRAMES = 12000, TICKS = 64 };
typedef struct { WbPacket original, fec, response, repeat; } Tick;
typedef struct { unsigned last, played, repaired, retries; } Result;
static Tick events[TICKS];

static bool burst_drop(uint32_t seq)
{
    return seq % 100 >= 44 && seq % 100 <= 46;
}

static void arrive(Tick *in, uint64_t now)
{
    if (in->response.len)
        assert(wb_ack(&tx, now, in->response.bytes, in->response.len));
    WbPacket *packets[] = {&in->original, &in->fec, &in->repeat};
    for (unsigned i = 0; i < 3; i++)
        if (packets[i]->len)
            wb_receive(&rx, now, packets[i]->bytes, packets[i]->len);
    in->original.len = in->fec.len = in->response.len = in->repeat.len = 0;
}

static void send_tick(Tick *dest, unsigned t, bool burst, Result *r)
{
    uint64_t now = t * 500;
    if (t % 5 == 0 && tx.last < FRAMES) {
        uint8_t bytes[4];
        wb_put32(bytes, tx.last + 1);
        assert(wb_send(&tx, now, bytes, 4, &dest->original, &dest->fec));
        if (burst && burst_drop(tx.last))
            dest->original.len = 0;
    }
    if (wb_retry(&tx, now, &dest->repeat))
        r->retries++;
}

static bool play_tick(Result *r, uint64_t now, bool burst)
{
    while (r->last < FRAMES) {
        enum WbResult result = wb_play(&rx, now, &out);
        if (result == WB_CLOSED)
            return false;
        if (result == WB_WAIT)
            return true;
        assert(out.seq == r->last + 1);
        r->last = out.seq;
        if (result == WB_PLAY) {
            assert(out.len == 4 && wb_get32(out.bytes) == out.seq);
            r->played++;
            r->repaired += burst && burst_drop(out.seq);
        }
    }
    return false;
}

static Result simulate(unsigned lag, unsigned shift, bool burst)
{
    WbConfig cfg = {42, 2500, 150000, 4, true, true};
    assert(wb_init(&tx, &rx, cfg));
    memset(events, 0, sizeof events);
    Result r;
    memset(&r, 0, sizeof r);
    for (unsigned t = 0; t < FRAMES * 5 + 1000; t++) {
        uint64_t now = t * 500;
        unsigned forward = lag + (t >= 30000 ? shift : 0);
        if (t == 30000 && !burst)
            assert(rx.target_us == 10000);
        arrive(&events[t % TICKS], now);
        wb_sack(&rx, now, &events[(t + lag) % TICKS].response);
        send_tick(&events[(t + forward) % TICKS], t, burst, &r);
        if (!play_tick(&r, now, burst))
            break;
    }
    printf("RTT=%u ms step=%u us played=%u/%u recovered=%u retries=%u last=%u\n",
           lag, shift * 500, r.played, FRAMES, r.repaired, r.retries, r.last);
    return r;
}

static void test_playout(void)
{
    const unsigned shifts[] = {18, 20, 21, 30};
    bool stable = true;
    for (unsigned i = 0; i < 4; i++) {
        Result r = simulate(9, shifts[i], false);
        unsigned allowed = shifts[i] <= 20 ? 0 : 8;
        assert(rx.resyncs == (shifts[i] > 20));
        if (r.last != FRAMES || r.played < FRAMES - allowed)
            stable = false;
    }
    Result wired = simulate(1, 0, true);
    Result medium = simulate(5, 0, true);
    Result wifi = simulate(9, 0, true);
    Result busy = simulate(22, 0, true);
    fflush(stdout);
    assert(stable);
    assert(wired.repaired == 360);
    assert(medium.repaired == 360 && medium.played == FRAMES);
    assert(wifi.repaired == 360 && wifi.played == FRAMES);
    assert(busy.repaired == 360 && busy.played == FRAMES);
}

static bool retry_at(uint64_t age)
{
    WbConfig cfg = {1, 2500, 150000, 0, true, true};
    assert(wb_init(&tx, &rx, cfg));
    for (unsigned i = 0; i < 20; i++) {
        uint64_t t = i * 2500;
        assert(wb_send(&tx, t, "x", 1, data, NULL));
        if (i != 16)
            assert(receive(0, t + 500));
        if (i % 2) {
            assert(wb_sack(&rx, t + 500, &ack));
            assert(wb_ack(&tx, t + 1500, ack.bytes, ack.len));
        }
    }
    assert(tx.rtt_us == 4000);
    return wb_retry(&tx, 40000 + age, &retry);
}

static void test_overdue_head(void)
{
    batch(0, 5);
    assert(receive(0, 0));
    expect(0, 4000);
    // The receive callback may run before the overdue playout callback.
    for (unsigned i = 1; i <= 3; i++) {
        uint64_t t = 4500 + i * 2500;
        assert(!receive(i, t));
        assert(wb_play(&rx, t, &out) == WB_GAP && out.seq == i + 1);
    }
    assert(receive(4, 14500));
    expect(4, 18500);
}

// seq is a non-wrapping u32. A sender that runs out starts a new stream
// (semfsd does this); the receiver ignores the restarted numbers until 1 s
// of silence closes the old stream, then a fresh receiver accepts it.
static void test_exhausted(void)
{
    WbRx spare;
    static WbTx spare_tx;
    batch(0, 1);
    assert(receive(0, 1000));
    tx.last = UINT32_MAX;
    assert(!wb_send(&tx, 2000, payload[0], 2, &data[1], NULL));
    assert(wb_init(&tx, &spare, lan) && tx.last == 0);
    assert(wb_send(&tx, 3000, payload[0], 2, &data[1], NULL));
    assert(wb_get32(data[1].bytes + 4) == 1);
    assert(!receive(1, 4000)); // old stream already has seq 1
    assert(wb_play(&rx, 1001000, &out) == WB_CLOSED);
    assert(wb_init(&spare_tx, &rx, lan));
    assert(receive(1, 1001001) && rx.next == 1);
}

int main(void)
{
    test_exhausted();
    test_config();
    test_overdue_head();
    assert(retry_at(24999) && wb_get32(retry.bytes + 4) == 17);
    assert(!retry_at(25000));
    test_order();
    test_sack();
    test_rto();
    test_parity();
    test_invalid();
    test_window();
    test_reuse();
    test_jitter(150000, 130000);
    test_jitter(20000, 20000);
    test_rtt();
    test_sizes();
    test_bad_parity();
    test_playout();
    puts("transport tests passed");
}
