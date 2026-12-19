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
    // A SACK's seq field is zero in every byte, not only the low ones.
    batch(0, 1);
    assert(receive(0, 0) && wb_sack(&rx, 2000, &ack));
    ack.bytes[4] = 1;
    assert(!wb_ack(&tx, 2001, ack.bytes, ack.len));
    ack.bytes[4] = 0;
    assert(wb_ack(&tx, 2001, ack.bytes, ack.len));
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
    // Each DATA earns one credit: three sends after a retry are not enough.
    batch(0, 0);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 0, "x", 1, data, NULL));
    assert(wb_retry(&tx, 5000, &retry));
    for (unsigned i = 0; i < 3; i++)
        assert(wb_send(&tx, 5001, "x", 1, data, NULL));
    assert(!wb_retry(&tx, 5002, &retry));
    assert(wb_send(&tx, 5002, "x", 1, data, NULL));
    assert(wb_retry(&tx, 5003, &retry) && wb_get32(retry.bytes + 4) == 2);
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
    // Seq 4 came 3T early (7.5 ms variation); the skip adds 3T for parity on top.
    expect(0, 17000);
    assert(wb_play(&rx, 19500, &out) == WB_GAP);
    assert(wb_play(&rx, 22000, &out) == WB_GAP && rx.gaps == 2);
    expect(3, 24500);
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
    // Same repair while the next group already holds DATA.
    WbPacket next_parity;
    batch(2, 0);
    assert(wb_send(&tx, 0, body, WB_BODY - 2, data, &parity));
    assert(wb_send(&tx, 0, body, 1, data + 1, &parity) && parity.len == WB_MTU);
    assert(wb_send(&tx, 0, body, 1, data + 2, &next_parity));
    assert(receive(1, 0) && receive(2, 0));
    assert(wb_receive(&rx, 0, parity.bytes, parity.len) && rx.recovered == 1);
}

static void test_bad_parity(void)
{
    batch(4, 4);
    assert(receive(0, 0) && receive(1, 0) && receive(3, 0));
    parity.bytes[17] = 2;
    assert(!wb_receive(&rx, 0, parity.bytes, parity.len));
    assert(!rx.recovered && rx.invalid == 1);
    parity.bytes[17] = 0;
    parity.bytes[16] = 8; // length XOR above 11 bits: corrupt, not stored
    assert(!wb_receive(&rx, 0, parity.bytes, parity.len) && rx.invalid == 2);
    parity.bytes[16] = 0;
    assert(wb_receive(&rx, 0, parity.bytes, parity.len) && rx.recovered == 1);
    // The rejected parity was undone exactly: the repaired DATA is the original.
    uint64_t due = rx.due;
    for (unsigned i = 0; i < 4; i++)
        expect(i, due + i * 2500);
}

// Corrupt or forged packets that pass the header check: each is counted as
// invalid and changes no output.
static void test_corrupt(void)
{
    batch(0, 1);
    assert(!wb_ack(&tx, 0, data[0].bytes, 24)); // DATA where a SACK belongs
    data[0].bytes[3] = 3;
    assert(!receive(0, 0) && rx.invalid == 1); // unknown type
    data[0].bytes[3] = WB_DATA;
    assert(!wb_receive(&rx, 0, data[0].bytes, WB_V2_HEADER) && rx.invalid == 2);
    assert(!rx.next); // nothing started
    // Parity narrower than DATA already seen in its group.
    batch(2, 2);
    assert(receive(0, 0));
    WbPacket narrow = parity;
    narrow.len = WB_V2_HEADER + 3;
    assert(!wb_receive(&rx, 0, narrow.bytes, narrow.len) && rx.invalid == 1);
    // Still refused when the byte it leaves out is zero.
    WbConfig two = lan;
    two.group = 2;
    assert(wb_init(&tx, &rx, two));
    assert(wb_send(&tx, 0, (const uint8_t[]){5, 0}, 2, &data[0], &parity));
    assert(wb_send(&tx, 0, (const uint8_t[]){7}, 1, &data[1], &parity));
    assert(receive(0, 0));
    narrow = parity;
    narrow.len = WB_V2_HEADER + 3;
    assert(!wb_receive(&rx, 0, narrow.bytes, narrow.len) && rx.invalid == 1 &&
           !rx.recovered);
    // Recovered length shorter than nonzero XOR bytes: rejected, then the
    // genuine parity still repairs the group.
    batch(4, 4);
    assert(receive(0, 0) && receive(1, 0) && receive(3, 0));
    parity.bytes[17] ^= 3; // recovered length 1, but payload[2] has 2 bytes
    assert(!wb_receive(&rx, 0, parity.bytes, parity.len) && rx.invalid == 1);
    parity.bytes[17] ^= 3;
    assert(wb_receive(&rx, 0, parity.bytes, parity.len) && rx.recovered == 1);
    // DATA longer than a stored parity: the group can no longer be trusted
    // for recovery, but the DATA itself still plays.
    batch(2, 2);
    assert(wb_receive(&rx, 0, parity.bytes, parity.len));
    data[1].len = WB_V2_HEADER + 3;
    assert(receive(1, 0) && rx.invalid == 1);
    assert(receive(0, 0) && !rx.recovered);
    assert(!rx.duplicates); // the closed group made no repair attempt
    uint64_t due = rx.due;
    assert(wb_play(&rx, due, &out) == WB_PLAY && out.seq == 1);
    assert(wb_play(&rx, due + 2500, &out) == WB_PLAY && out.len == 3);
    // FEC on: a DATA body that leaves no room for the length field.
    uint8_t body[WB_BODY] = {0};
    batch(2, 0);
    assert(!wb_send(&tx, 0, body, WB_BODY - 1, data, &parity));
    batch(0, 0);
    assert(wb_send(&tx, 0, body, WB_BODY - 1, data, NULL));
    WbConfig cfg = lan;
    cfg.group = 2;
    static WbTx unused;
    assert(wb_init(&unused, &rx, cfg));
    assert(!receive(0, 0) && rx.invalid == 1);
}

// The API requires nondecreasing time. A clock that steps back anyway (the
// realtime fallback in monotime.h) must fail closed, never replay or crash.
static void test_clock(void)
{
    batch(0, 2);
    assert(receive(0, 1000));
    assert(wb_play(&rx, 1000 + 999999, &out) != WB_CLOSED); // 1 s - 1 us
    batch(0, 2);
    assert(receive(0, 1000));
    assert(wb_play(&rx, 1000 + 1000000, &out) == WB_CLOSED); // exactly 1 s
    assert(!wb_sack(&rx, 1000 + 1000001, &ack));
    batch(0, 2);
    assert(receive(0, 1000));
    assert(!receive(1, 999) && rx.invalid == 1); // 1 us back: closed
    assert(wb_play(&rx, 5000, &out) == WB_CLOSED);
    // TX: an ACK or retry check from the past treats pending DATA as expired.
    batch(0, 0);
    for (unsigned i = 0; i < 4; i++)
        assert(wb_send(&tx, 10000, "x", 1, data, NULL));
    assert(!wb_retry(&tx, 9999, &retry));
    for (unsigned i = 1; i <= 4; i++)
        assert(!tx.pending[i].data.seq);
    assert(!tx.rtt.count);
}

// Receiver process paused for 0.5 s (scheduler, SIGSTOP, VM pause) while the
// sender keeps going: the backlog arrives at once. Frames whose deadline
// passed are gaps, the session survives, and later frames play on time.
static void test_stall(void)
{
    batch(0, 0);
    unsigned played = 0, gaps = 0, last = 0;
    for (unsigned i = 0; i < 400; i++) {
        uint64_t sent = (uint64_t)i * 2500, now = sent + 1000;
        assert(wb_send(&tx, sent, "x", 1, data, NULL));
        if (now >= 100000 && now < 600000)
            now = 600000; // queued in the socket until the process resumes
        assert(!wb_receive(&rx, now, data->bytes, data->len) ||
               wb_get32(data->bytes + 4) == i + 1);
        enum WbResult r;
        while ((r = wb_play(&rx, now, &out)) == WB_PLAY || r == WB_GAP) {
            assert(out.seq == ++last);
            played += r == WB_PLAY;
            gaps += r == WB_GAP;
        }
        assert(r == WB_WAIT);
    }
    // Deadlines up to 600 ms (number 239 at a 4 ms target) were missed.
    assert(gaps == 239 - 40 && rx.late == gaps && played + gaps == last);
    assert(last >= 398 && !rx.resyncs);
}

// Network faults from a fixed LCG with XOR4 on: ~3% DATA lost, ~4%
// duplicated, and a quarter of ticks held back one period so they arrive
// after the next tick's packets (reordered, 2.5 ms late or more, which the
// LAN target must learn). Output stays in order, every played payload is the
// one sent, and exactly the groups with two or more losses leave gaps.
static void test_shuffle(bool wifi)
{
    enum { N = 4000 };
    static uint8_t lost[N + 1];
    WbPacket fresh[3], held[3];
    unsigned nfresh, nheld = 0, played = 0;
    WbConfig cfg = lan;
    cfg.group = 4;
    cfg.retry = false;
    cfg.wifi = wifi;
    assert(wb_init(&tx, &rx, cfg));
    uint32_t state = 42, last = 0;
    for (unsigned i = 1; i <= N + 40; i++) {
        uint64_t now = (uint64_t)i * 2500;
        nfresh = 0;
        state = state * 1103515245u + 12345u;
        unsigned roll = state >> 16 & 1023;
        if (i <= N) {
            uint8_t body[4];
            wb_put32(body, i);
            WbPacket p;
            assert(wb_send(&tx, now, body, sizeof body, &fresh[0], &p));
            if (roll < 31 && i > 1)
                lost[i] = 1;
            else
                nfresh++;
            if (roll >= 31 && roll < 72)
                fresh[nfresh++] = fresh[0];
            if (p.len)
                fresh[nfresh++] = p;
        }
        if (!nheld && roll >= 768) { // hold this tick's packets one period
            memcpy(held, fresh, sizeof fresh);
            nheld = nfresh;
            nfresh = 0;
        }
        for (unsigned k = 0; k < nfresh; k++)
            wb_receive(&rx, now + 500, fresh[k].bytes, fresh[k].len);
        if (nheld && nfresh) { // last tick's packets, after this tick's
            for (unsigned k = 0; k < nheld; k++)
                wb_receive(&rx, now + 500, held[k].bytes, held[k].len);
            nheld = 0;
        }
        enum WbResult r;
        while (last < N && (r = wb_play(&rx, now + 500, &out)) != WB_WAIT) {
            assert(r != WB_CLOSED && out.seq == ++last);
            if (r == WB_PLAY) {
                assert(out.len == 4 && wb_get32(out.bytes) == out.seq);
                played++;
            }
        }
    }
    unsigned single = 0, unrecoverable = 0;
    for (unsigned g = 1; g + 3 <= N; g += 4) {
        unsigned miss = lost[g] + lost[g + 1] + lost[g + 2] + lost[g + 3];
        single += miss == 1;
        unrecoverable += miss >= 2 ? miss : 0;
    }
    printf("faults %s: played=%u/%u single=%u unrecoverable=%u fec=%u gaps=%u "
           "dup=%u late=%u target_us=%u\n", wifi ? "wifi" : "lan", played, last, single, unrecoverable,
           (unsigned)rx.recovered, (unsigned)rx.gaps,
           (unsigned)rx.duplicates, (unsigned)rx.late, (unsigned)rx.target_us);
    assert(last == N && played + rx.gaps == N && !rx.invalid);
    assert(!rx.late && rx.gaps == unrecoverable && rx.recovered >= single);
}

static uint64_t clock_us;
static WbPacket line[4][4];
static unsigned queued[4];

static void begin(WbConfig cfg)
{
    assert(wb_init(&tx, &rx, cfg));
    clock_us = 0;
    memset(queued, 0, sizeof queued);
}

// n DATA one period apart. Every reorder-th (0: none) is held one period and
// arrives after the next one; with dup each DATA arrives again two periods on.
static unsigned stream(unsigned n, unsigned reorder, bool dup)
{
    unsigned gaps = rx.gaps;
    for (unsigned i = 0; i < n; i++) {
        uint64_t now = clock_us += 2500;
        unsigned t = (unsigned)(now / 2500), s = t % 4;
        WbPacket p, q;
        assert(wb_send(&tx, now, "x", 1, &p, &q));
        unsigned to = (t + (reorder && i % reorder == 0)) % 4;
        line[to][queued[to]++] = p;
        if (q.len)
            line[s][queued[s]++] = q;
        if (dup)
            line[(t + 2) % 4][queued[(t + 2) % 4]++] = p;
        // Newest first: this tick's DATA, then the held one, then the copy.
        while (queued[s]--)
            wb_receive(&rx, now, line[s][queued[s]].bytes, line[s][queued[s]].len);
        queued[s] = 0;
        enum WbResult r;
        while (rx.next <= tx.last && (r = wb_play(&rx, now, &out)) != WB_WAIT)
            assert(r == WB_PLAY || r == WB_GAP);
    }
    return rx.gaps - gaps;
}

static void test_clean(bool wifi, unsigned group)
{
    WbConfig cfg = lan;
    cfg.wifi = wifi;
    cfg.group = group;
    cfg.retry = false;
    begin(cfg);
    assert(!stream(4000, 0, false) && !rx.late);
    printf("clean %s xor%u: target_us=%u\n", wifi ? "wifi" : "lan", group,
           (unsigned)rx.target_us);
    assert(rx.target_us == (wifi ? 10000u : 2000u));
}

// Reordering raises the LAN target only while it lasts; copies add nothing.
static void test_reorder(void)
{
    WbConfig cfg = lan;
    cfg.retry = false;
    begin(cfg);
    assert(!stream(1000, 0, false) && rx.target_us == 2000);
    // One reorder on a 2 ms target is late once; one sample stays under the p95.
    assert(stream(2, 2, false) == 1 && rx.late == 1);
    assert(!stream(1000, 0, false) && rx.target_us == 2000 && rx.late == 1);
    stream(64, 4, false); // the first held DATA arrive before the history knows
    uint32_t late = rx.late;
    assert(!stream(1000, 4, false) && rx.late == late && rx.target_us == 4500);
    printf("reorder lan: late=%u while adapting, target_us=%u\n",
           (unsigned)late, (unsigned)rx.target_us);
    // Two copies are still queued at the end.
    assert(!stream(1000, 4, true) && rx.target_us == 4500 && rx.duplicates == 998);
    assert(!stream(1000, 0, true) && rx.target_us == 2000);
    // A late DATA sampled once, at any distance behind the newest: its copy
    // is late too but measures nothing new.
    WbPacket a, m, b;
    assert(wb_send(&tx, clock_us += 2500, "a", 1, &a, NULL));
    assert(wb_send(&tx, clock_us += 2500, "m", 1, &m, NULL));
    assert(wb_send(&tx, clock_us += 2500, "b", 1, &b, NULL));
    assert(wb_receive(&rx, clock_us, b.bytes, b.len));
    clock_us += 5000;
    while (wb_play(&rx, clock_us, &out) != WB_WAIT)
        ;
    unsigned head = rx.variation.head;
    assert(!wb_receive(&rx, clock_us, a.bytes, a.len));
    assert(rx.variation.head == (head + 1) % WB_HISTORY);
    assert(!wb_receive(&rx, clock_us + 2500, a.bytes, a.len));
    assert(rx.variation.head == (head + 1) % WB_HISTORY);
    assert(!wb_receive(&rx, clock_us + 2500, m.bytes, m.len));
    assert(rx.variation.head == (head + 2) % WB_HISTORY);
    // A late DATA that was the newest number is remembered as sampled once a
    // newer one arrives; its copy is neither sampled nor counted as a late run.
    WbPacket c, d;
    assert(wb_send(&tx, clock_us += 2500, "c", 1, &c, NULL));
    assert(wb_send(&tx, clock_us += 2500, "d", 1, &d, NULL));
    clock_us += 20000;
    while (wb_play(&rx, clock_us, &out) != WB_WAIT)
        ;
    head = rx.variation.head;
    assert(!wb_receive(&rx, clock_us, c.bytes, c.len));
    assert(!wb_receive(&rx, clock_us + 2500, d.bytes, d.len));
    assert(rx.variation.head == (head + 2) % WB_HISTORY);
    assert(!wb_receive(&rx, clock_us + 2500, c.bytes, c.len));
    assert(rx.variation.head == (head + 2) % WB_HISTORY);
    assert(rx.late_seq == wb_get32(d.bytes + 4) && rx.late_run == 2);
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
    c = lan;
    c.period_us = 50000; // the longest period is allowed
    assert(wb_init(&tx, &rx, c));
    c.period_us++;
    assert(!wb_init(&tx, &rx, c));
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

// SACK for ack from a receiver that has every seq up to it except lost.
static void sack_except(uint32_t ack, const uint32_t *lost, unsigned nlost,
                        uint64_t now)
{
    uint64_t mask = 0;
    for (uint32_t d = 1; d <= 64 && d < ack; d++) {
        bool missing = false;
        for (unsigned i = 0; i < nlost; i++)
            missing |= lost[i] == ack - d;
        if (!missing)
            mask |= UINT64_C(1) << (d - 1);
    }
    uint8_t p[24] = {'W', 'B', 2, WB_SACK};
    wb_put32(p + 8, ack);
    wb_put32(p + 12, tx.cfg.session);
    wb_put32(p + 16, (uint32_t)(mask >> 32));
    wb_put32(p + 20, (uint32_t)mask);
    assert(wb_ack(&tx, now, p, sizeof p));
}

// Wi-Fi sender: seq 1..n one period apart, each acked 1 ms after it is sent
// unless it is in lost.
static void lossy(uint32_t n, const uint32_t *lost, unsigned nlost)
{
    WbConfig cfg = {1, 2500, 150000, 0, true, true};
    assert(wb_init(&tx, &rx, cfg));
    for (uint32_t seq = 1; seq <= n; seq++) {
        uint64_t t = (uint64_t)(seq - 1) * 2500;
        assert(wb_send(&tx, t, "x", 1, data, NULL));
        bool missing = false;
        for (unsigned i = 0; i < nlost; i++)
            missing |= lost[i] == seq;
        if (!missing)
            sack_except(seq, lost, nlost, t + 1000);
    }
}

// How long a lost DATA stays worth retrying on Wi-Fi.
static void test_retry_reserve(void)
{
    // A hole next to another hole is a burst and gets the 75 ms reserve;
    // the lower one is retried first.
    lossy(20, (const uint32_t[]){10, 11}, 2);
    assert(wb_retry(&tx, 22500 + 40000, &retry) &&
           wb_get32(retry.bytes + 4) == 10);
    // A lone hole at seq 1 is not a burst: 30 ms, so not at 45 ms.
    lossy(20, (const uint32_t[]){1}, 1);
    assert(!wb_retry(&tx, 45000, &retry));
    lossy(20, (const uint32_t[]){1, 2}, 2);
    assert(wb_retry(&tx, 45000, &retry) && wb_get32(retry.bytes + 4) == 1);
    // Tail loss with a full RTT history: the limit starts at 30 ms and drops
    // 1 ms per 128 DATA since the last hole (seq 150): 29 ms for seq 401.
    for (unsigned run = 0; run < 2; run++) {
        lossy(400, (const uint32_t[]){150}, 1);
        assert(tx.rtt.count == WB_HISTORY && tx.rtt_us == 1000);
        assert(wb_send(&tx, 1000000, "x", 1, data, NULL)); // seq 401
        // age + RTT + 1 ms must stay under 29 ms
        bool sent = wb_retry(&tx, 1000000 + 26999 + run, &retry);
        assert(sent == !run);
    }
}

// A LAN receiver caps its jitter target at 10 ms however late DATA runs.
static void test_jitter_cap(void)
{
    WbConfig cfg = {1, 2500, 150000, 0, false, false};
    assert(wb_init(&tx, &rx, cfg));
    for (unsigned i = 0; i <= 16; i++) {
        assert(wb_send(&tx, i * 2500, "x", 1, data, NULL));
        receive(0, i < 16 ? i * 2500 : 161212);
    }
    assert(rx.variation.count == 16 && rx.target_us == 10000);
}

// The path delay steps up by 20 ms: after three paced late DATA the receiver
// moves its deadline so the following DATA play again.
static void test_resync(void)
{
    batch(0, 0);
    unsigned played = 0;
    for (uint32_t seq = 1; seq <= 40; seq++) {
        uint64_t sent = (uint64_t)(seq - 1) * 2500;
        uint64_t now = sent + (seq == 1 ? 1000 : 20000);
        assert(wb_send(&tx, sent, "x", 1, data, NULL));
        enum WbResult r;
        while ((r = wb_play(&rx, now, &out)) != WB_WAIT)
            played += r == WB_PLAY;
        receive(0, now);
    }
    // Without the move every DATA after seq 1 would arrive past its deadline.
    assert(rx.resyncs == 1 && played == 27);
}

// The sender runs a whole window ahead of our playout, paced: after three
// such DATA the receiver skips to them instead of dropping every one.
static void test_ahead(void)
{
    batch(0, 0);
    assert(wb_send(&tx, 0, "x", 1, data, NULL) && receive(0, 1000));
    tx.last = 200; // as if 200 slots were sent while we played nothing
    unsigned played = 0;
    for (uint32_t i = 1; i <= 40; i++) {
        uint64_t sent = (uint64_t)i * 2500, now = sent + 1000;
        assert(wb_send(&tx, sent, "x", 1, data, NULL));
        receive(0, now);
        enum WbResult r;
        while ((r = wb_play(&rx, now, &out)) != WB_WAIT && r != WB_CLOSED)
            played += r == WB_PLAY;
    }
    assert(rx.outside == 3 && rx.resyncs == 1 && played >= 35);
}

// A 100 Hz kernel rounds poll(1 ms) up to two 10 ms ticks (OpenBSD, NetBSD):
// the sender sends every slot that came due once per 20 ms and the receiver
// reads them 3 ms later, eight at once, `spread` apart on a slow host.
// With `straggle`, the slot that comes due within that time after the tick
// leaves then, on its own (another wakeup: a SACK, a client), and the
// receiver's own tick plays what came due before each read.
// Arrivals one T apart never occur.
static unsigned ticks(uint64_t from, uint64_t to, uint64_t slot,
                      uint64_t spread, uint64_t straggle)
{
    static WbPacket queue[18];
    unsigned played = 0;
    for (uint64_t now = from; now < to; now += 20000) {
        for (uint64_t at_tick = 0; at_tick <= straggle; at_tick += straggle) {
            uint64_t sent = now + at_tick;
            unsigned n = 0;
            for (; slot <= sent; slot += 2500, n += 1 + (queue[n + 1].len > 0))
                assert(wb_send(&tx, sent, "x", 1, &queue[n], &queue[n + 1]));
            for (unsigned i = 0; i < n; i++) {
                uint64_t at = sent + 3000 + i * spread; // plays between reads
                enum WbResult r;
                // The receiver's own tick plays what came due before a read.
                while (straggle && (r = wb_play(&rx, at, &out)) != WB_WAIT)
                    played += r == WB_PLAY;
                wb_receive(&rx, at, queue[i].bytes, queue[i].len);
                while ((spread || i == n - 1) &&
                       (r = wb_play(&rx, at, &out)) != WB_WAIT) {
                    assert(r != WB_CLOSED);
                    played += r == WB_PLAY;
                }
            }
            if (!straggle)
                break;
        }
    }
    return played;
}

// The receiver fell a window behind (it started on a backlog). Batches are
// paced per number, so it skips to them once instead of dropping all and
// closing after 1 s.
static void test_ticks(void)
{
    WbConfig cfg = {1, 2500, 150000, 4, false, false};
    assert(wb_init(&tx, &rx, cfg));
    WbPacket p, q;
    assert(wb_send(&tx, 0, "x", 1, &p, &q) && wb_receive(&rx, 1000, p.bytes, p.len));
    tx.last = 200;
    unsigned played = ticks(20000, 2000000, 20000, 0, 0);
    printf("ticks ahead: played=%u gaps=%u resyncs=%u\n", played,
           (unsigned)rx.gaps, (unsigned)rx.resyncs);
    assert(rx.resyncs == 1);
    // The first DATA left at once, mid-tick; every later batch waited for a
    // tick, up to 17.5 ms more than the LAN jitter cap covers. The first
    // member of each batch is late until the schedule moves.
    assert(wb_init(&tx, &rx, cfg));
    assert(wb_send(&tx, 1000, "x", 1, &p, &q) && wb_receive(&rx, 4000, p.bytes, p.len));
    played = ticks(20000, 2000000, 3500, 0, 0);
    printf("ticks late: played=%u gaps=%u resyncs=%u\n", played,
           (unsigned)rx.gaps, (unsigned)rx.resyncs);
    assert(rx.resyncs == 1 && rx.gaps <= 8);
    // The same with the batch read over 4 ms: its late head and on-time tail
    // are still one batch. Counted apart, the tail ended every late run, and
    // a third of each batch stayed late for good (NetBSD CI).
    assert(wb_init(&tx, &rx, cfg));
    played = ticks(20000, 2000000, 13000, 250, 0);
    printf("ticks late, spread: played=%u gaps=%u resyncs=%u\n", played,
           (unsigned)rx.gaps, (unsigned)rx.resyncs);
    assert(rx.resyncs == 1 && rx.gaps <= 8);
    // Seven DATA at the tick, the eighth 2.5 ms later and on time. The eight
    // came faster than they were numbered, so they are one batch. Counted
    // apart, the eighth ended every late run: no move, and three of eight
    // late for good (NetBSD CI: UDP catch-up of 2200 records over 20 s). The
    // move comes with the third batch; up to six heads of each are late.
    assert(wb_init(&tx, &rx, cfg));
    assert(wb_send(&tx, 1000, "x", 1, &p, &q) && wb_receive(&rx, 4000, p.bytes, p.len));
    played = ticks(20000, 2000000, 3500, 0, 2500);
    printf("ticks late, straggler: played=%u gaps=%u resyncs=%u\n", played,
           (unsigned)rx.gaps, (unsigned)rx.resyncs);
    assert(rx.resyncs == 1 && rx.gaps <= 18);
}

int main(void)
{
    test_retry_reserve();
    test_jitter_cap();
    test_resync();
    test_ahead();
    test_ticks();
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
    test_corrupt();
    test_clock();
    test_stall();
    test_shuffle(true);
    test_shuffle(false);
    test_clean(false, 0);
    test_clean(true, 0);
    test_clean(false, 4);
    test_reorder();
    test_playout();
    puts("transport tests passed");
}
