#include "transport.h"
#include "frame.h"
#include <string.h>

static uint32_t min32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint32_t initial_delay(WbConfig cfg)
{
    return min32(cfg.budget_us, cfg.wifi ? 30000 : 4000);
}

static uint32_t retry_reserve(WbConfig cfg, bool burst)
{
    // Paired holes can require a feedback round trip plus a full retry.
    if (burst && cfg.wifi)
        return min32(cfg.budget_us, 75000);
    return initial_delay(cfg);
}

bool wb_init(WbTx *tx, WbRx *rx, WbConfig c)
{
    if (!c.session || c.period_us < 2500 || c.period_us > 50000 ||
        c.budget_us < (c.wifi ? 10000u : 2000u) || c.group == 1 || c.group > 8 ||
        (c.group && (c.group - 1) * c.period_us + 1000 >= c.budget_us) ||
        c.budget_us > (uint64_t)WB_WINDOW * c.period_us) // TX ring must cover it
        return false;
    memset(tx, 0, sizeof *tx);
    memset(rx, 0, sizeof *rx);
    tx->cfg = rx->cfg = c;
    tx->rtt_us = c.wifi ? 75000 : 2000;
    rx->target_us = initial_delay(c);
    return true;
}

static void sample(WbHistory *h, uint64_t value)
{
    h->samples[h->head] = value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
    h->head = (h->head + 1) % WB_HISTORY;
    if (h->count < WB_HISTORY)
        h->count++;
}

static uint32_t p95(const WbHistory *h)
{
    uint32_t sorted[WB_HISTORY];
    for (unsigned i = 0; i < h->count; i++) {
        unsigned j = i;
        while (j && sorted[j - 1] > h->samples[i]) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = h->samples[i];
    }
    return sorted[(95 * h->count - 1) / 100];
}

static bool header_ok(const uint8_t *p, size_t n, uint32_t session)
{
    return p && n >= WB_V2_HEADER && n <= WB_MTU && p[0] == 'W' &&
           p[1] == 'B' && p[2] == 2 && wb_get32(p + 12) == session;
}

static uint8_t *header(WbPacket *p, uint8_t type, uint32_t session,
                       uint32_t seq, uint32_t ack, size_t body)
{
    p->bytes[0] = 'W';
    p->bytes[1] = 'B';
    p->bytes[2] = 2;
    p->bytes[3] = type;
    wb_put32(p->bytes + 4, seq);
    wb_put32(p->bytes + 8, ack);
    wb_put32(p->bytes + 12, session);
    p->len = WB_V2_HEADER + body;
    return p->bytes + WB_V2_HEADER;
}

static void encode_data(WbPacket *p, uint32_t session, const WbData *d)
{
    memcpy(header(p, WB_DATA, session, d->seq, 0, d->len), d->bytes, d->len);
}

static bool valid_size(size_t len, unsigned group)
{
    return len && len <= (size_t)(group ? WB_BODY - 2 : WB_BODY);
}

static void save(WbData *d, uint32_t seq, const void *data, size_t len)
{
    d->seq = seq;
    d->len = (uint16_t)len;
    memcpy(d->bytes, data, len);
}

static void mix(WbGroup *g, const uint8_t *bytes, uint16_t len)
{
    for (unsigned i = 0; i < len; i++)
        g->bytes[i] ^= bytes[i];
    if (len > g->width)
        g->width = len;
}

static void add_data(WbGroup *g, const WbData *d)
{
    g->seen |= 1u << (d->seq - g->base);
    g->lengths ^= d->len;
    mix(g, d->bytes, d->len);
}

static void parity_out(WbTx *tx, const WbData *d, WbPacket *out)
{
    WbGroup *g = &tx->block;
    if ((d->seq - 1) % tx->cfg.group == 0) {
        memset(g, 0, sizeof *g);
        g->base = d->seq;
    }
    add_data(g, d);
    if (d->seq - g->base + 1 != tx->cfg.group)
        return;
    uint8_t *p = header(out, WB_XOR, tx->cfg.session, g->base, 0, 2 + g->width);
    p[0] = (uint8_t)(g->lengths >> 8);
    p[1] = (uint8_t)g->lengths;
    memcpy(p + 2, g->bytes, g->width);
}

bool wb_send(WbTx *tx, uint64_t now, const void *data, size_t len,
             WbPacket *packet, WbPacket *parity)
{
    if (!packet || !data || !valid_size(len, tx->cfg.group) || tx->last == UINT32_MAX ||
        (tx->cfg.group && !parity) || parity == packet)
        return false;
    uint32_t seq = tx->last + 1;
    WbPending *p = &tx->pending[seq % WB_WINDOW];
    if (p->data.seq && now - p->sent < tx->cfg.budget_us)
        return false;
    save(&p->data, seq, data, len);
    p->sent = now;
    p->retried = false;
    p->burst = false;
    p->higher = 0;
    tx->last = seq;
    tx->credit = min32(tx->credit + 1, 4);
    encode_data(packet, tx->cfg.session, &p->data);
    if (parity) {
        parity->len = 0;
        if (tx->cfg.group)
            parity_out(tx, &p->data, parity);
    }
    return true;
}

static bool included(uint32_t seq, uint32_t ack, uint64_t mask)
{
    if (!seq || seq > ack)
        return false;
    uint32_t d = ack - seq;
    return !d || (d <= 64 && (mask & (UINT64_C(1) << (d - 1))));
}

static void acknowledge(WbTx *tx, WbPending *p, uint64_t now)
{
    if (!p->retried) {
        sample(&tx->rtt, now - p->sent);
        if (tx->rtt.count >= 16)
            tx->rtt_us = p95(&tx->rtt);
    }
    // Count each higher sequence only once, even across repeated SACKs.
    for (unsigned i = 0; i < WB_WINDOW; i++) {
        WbPending *q = &tx->pending[i];
        if (q->data.seq && q->data.seq < p->data.seq)
            q->higher++;
    }
    p->data.seq = 0;
}

bool wb_ack(WbTx *tx, uint64_t now, const void *wire, size_t len)
{
    const uint8_t *p = wire;
    if (len != 24 || !header_ok(p, len, tx->cfg.session) ||
        p[3] != WB_SACK || wb_get32(p + 4))
        return false;
    uint32_t ack = wb_get32(p + 8);
    uint64_t mask = (uint64_t)wb_get32(p + 16) << 32 | wb_get32(p + 20);
    if (!ack || ack > tx->last || (ack <= 64 && (mask >> (ack - 1))))
        return false;
    for (unsigned i = 0; i < WB_WINDOW; i++) {
        WbPending *q = &tx->pending[i];
        if (now - q->sent >= tx->cfg.budget_us)
            q->data.seq = 0;
        else if (included(q->data.seq, ack, mask))
            acknowledge(tx, q, now);
        else if (q->data.seq && q->data.seq < ack) {
            uint32_t seq = q->data.seq;
            if (seq > tx->last_hole)
                tx->last_hole = seq;
            if (!included(seq + 1, ack, mask) || (seq > 1 && !included(seq - 1, ack, mask)))
                q->burst = true;
        }
    }
    return true;
}

static uint32_t playout_limit(const WbTx *tx, const WbPending *p)
{
    // Without a SACK hole, only model the receiver's decay after a full window.
    if (tx->rtt.count < 16 || (!p->higher && tx->rtt.count < WB_HISTORY))
        return tx->cfg.budget_us;
    if (p->higher)
        return retry_reserve(tx->cfg, p->burst);
    uint32_t initial = initial_delay(tx->cfg);
    uint32_t floor = tx->cfg.wifi ? 10000 : 2000;
    uint64_t decay = (uint64_t)(tx->last - tx->last_hole) / WB_HISTORY * 1000;
    return initial - (decay < initial - floor ? (uint32_t)decay : initial - floor);
}

static bool eligible(const WbTx *tx, const WbPending *p, uint64_t age)
{
    uint64_t rtt = tx->rtt_us, timeout = (3 * rtt + 1) / 2;
    return tx->cfg.retry && tx->credit == 4 && !p->retried &&
           (p->higher >= 2 || (age >= 2 * tx->cfg.period_us && age >= timeout)) &&
           age + rtt + 1000 < playout_limit(tx, p);
}

bool wb_retry(WbTx *tx, uint64_t now, WbPacket *packet)
{
    WbPending *best = NULL;
    for (unsigned i = 0; i < WB_WINDOW; i++) {
        WbPending *p = &tx->pending[i];
        if (!p->data.seq)
            continue;
        uint64_t age = now - p->sent;
        if (age >= tx->cfg.budget_us)
            p->data.seq = 0;
        else if (eligible(tx, p, age) && (!best || p->data.seq < best->data.seq))
            best = p;
    }
    if (!best)
        return false;
    encode_data(packet, tx->cfg.session, &best->data);
    best->retried = true;
    tx->credit = 0;
    return true;
}

static uint32_t jitter_target(const WbRx *rx)
{
    const WbHistory *h = &rx->variation;
    uint32_t floor = rx->cfg.wifi ? 10000 : 2000;
    uint32_t cap = min32(rx->cfg.budget_us, rx->cfg.wifi ? 130000 : 10000);
    return floor + (h->count ? min32(p95(h), cap - floor) : 0);
}

static void adjust_target(WbRx *rx)
{
    WbHistory *h = &rx->variation;
    uint32_t target = jitter_target(rx);
    if (target > rx->target_us || !h->head)
        rx->target_us = target + 1000 < rx->target_us ? rx->target_us - 1000 : target;
}

static void adapt(WbRx *rx, uint64_t now, uint32_t seq)
{
    uint64_t dt = now - rx->sample_us, variation;
    if (seq <= rx->sample_seq) {
        // As in RFC 3550 6.4.1, out-of-sequence arrivals count: a reordered
        // DATA is late by its distance behind the newest number, once per number.
        uint32_t d = rx->sample_seq - seq;
        uint64_t bit = d && d <= 64 ? UINT64_C(1) << (d - 1) : 0;
        if (!bit || (rx->sampled & bit))
            return;
        rx->sampled |= bit;
        variation = dt + (uint64_t)d * rx->cfg.period_us;
    } else {
        uint32_t d = seq - rx->sample_seq;
        uint64_t expected = (uint64_t)d * rx->cfg.period_us;
        bool first = !rx->sample_seq;
        rx->sampled = (d < 64 ? rx->sampled << d : 0) |
                      (d <= 64 ? UINT64_C(1) << (d - 1) : 0);
        rx->sample_seq = seq;
        rx->sample_us = now;
        if (first)
            return;
        variation = dt > expected ? dt - expected : expected - dt;
    }
    WbHistory *h = &rx->variation;
    sample(h, variation);
    if (h->head % 16 == 0)
        adjust_target(rx);
}

static void mark(WbRx *rx, uint32_t seq, uint64_t now, bool recovered)
{
    bool immediate = recovered || seq - rx->highest != 1;
    if (seq > rx->highest) {
        uint32_t d = seq - rx->highest;
        rx->mask = d >= 64 ? 0 : rx->mask << d;
        if (rx->highest && d <= 64)
            rx->mask |= UINT64_C(1) << (d - 1);
        rx->highest = seq;
    } else if (seq < rx->highest && rx->highest - seq <= 64) {
        rx->mask |= UINT64_C(1) << (rx->highest - seq - 1);
    }
    rx->last_us = now;
    if (!rx->pending)
        rx->ack_due = now + 2000;
    if (++rx->pending >= 2 || immediate)
        rx->ack_due = now;
}

static bool expired(WbRx *rx, uint64_t now)
{
    if (rx->next && now - rx->last_us >= 1000000)
        rx->cfg.session = 0;
    return !rx->cfg.session;
}

bool wb_sack(WbRx *rx, uint64_t now, WbPacket *packet)
{
    if (expired(rx, now) || !rx->pending || now < rx->ack_due)
        return false;
    uint8_t *p = header(packet, WB_SACK, rx->cfg.session, 0, rx->highest, 8);
    wb_put32(p, (uint32_t)(rx->mask >> 32));
    wb_put32(p + 4, (uint32_t)rx->mask);
    rx->pending = 0;
    return true;
}

static bool invalid(WbRx *rx)
{
    rx->invalid++;
    return false;
}

// Arrivals each less than T/2 after the one before are one batch: a queued
// backlog, or a sender or receiver that a 100 Hz kernel wakes once per 10-20
// ms tick, which a slow host spreads over more than T/2. So is an arrival
// under T/2 per number after the batch's first: the last slot of a tick that
// left on the sender's next wakeup, a few ms after the rest. A batch counts
// once. Batches are paced if 0.5T-2T apart per number advanced.
static int pace(uint32_t period, uint64_t spacing, uint32_t numbers)
{
    uint64_t span = (uint64_t)numbers * period;
    if (spacing < period / 2)
        return 0;
    return spacing >= span / 2 && spacing <= 2 * span ? 1 : -1;
}

static void track_late(WbRx *rx, uint64_t now, uint32_t seq, bool batched)
{
    uint32_t period = rx->cfg.period_us;
    int paced = pace(period, now - rx->late_us, seq - rx->late_seq);
    if ((!paced || batched) && rx->late_run)
        return;
    rx->late_run = paced > 0 ? rx->late_run + 1 : 1;
    rx->late_seq = seq;
    rx->late_us = now;
    if (rx->late_run < 3 || now < rx->resync_after)
        return;
    // If the overdue head is still pending, report its gap before shifting time.
    // Past the head, numbers before seq keep their order and play at once.
    if (seq == rx->next)
        rx->resume_us = now + period + rx->target_us;
    else if (seq < rx->next)
        rx->due = now + (uint64_t)(rx->next - seq) * period + rx->target_us;
    else
        rx->due = now - (uint64_t)(seq - rx->next) * period + rx->target_us;
    rx->scheduled_us = rx->target_us;
    rx->resync_after = now + 250000;
    rx->late_run = 0;
    rx->resyncs++;
}

// The mirror of track_late: paced new DATA a whole window ahead means our
// playout fell behind the sender (a stall, a delay that only grew). Retries
// still land in the window and keep the stream open, so without a move only
// they would ever play. Skip to the sender; the layer above asks for the rest.
static bool track_ahead(WbRx *rx, uint64_t now, uint32_t seq, bool batched)
{
    uint32_t period = rx->cfg.period_us;
    int paced = pace(period, now - rx->ahead_us, seq - rx->ahead_seq);
    if ((!paced || batched) && rx->ahead_run)
        return false;
    rx->ahead_run = paced > 0 ? rx->ahead_run + 1 : 1;
    rx->ahead_seq = seq;
    rx->ahead_us = now;
    if (rx->ahead_run < 3)
        return false;
    rx->gaps += seq - rx->next;
    rx->next = seq;
    rx->due = now + rx->target_us;
    rx->scheduled_us = rx->target_us;
    rx->resume_us = 0;
    rx->ahead_run = 0;
    rx->resyncs++;
    return true;
}

static bool in_window(WbRx *rx, uint32_t seq, uint64_t now, bool original)
{
    bool batched = rx->batched;
    if (included(seq, rx->highest, rx->mask)) {
        rx->duplicates++;
        rx->pending = 1;
        rx->ack_due = now;
        return false;
    }
    if (seq >= rx->next && seq - rx->next >= WB_WINDOW) {
        rx->outside++;
        if (!original || !track_ahead(rx, now, seq, batched))
            return false;
    }
    // A late arrival still measures variation, but cannot reclaim its deadline.
    bool fresh = original && seq > rx->highest && seq > rx->sample_seq;
    if (original)
        adapt(rx, now, seq);
    if (seq < rx->next || now > rx->due + (uint64_t)(seq - rx->next) * rx->cfg.period_us) {
        if (fresh)
            track_late(rx, now, seq, batched);
        rx->late++;
        return false;
    }
    // On time in the batch that brought late DATA does not end their run.
    if (fresh && !batched)
        rx->late_run = 0;
    return true;
}

static WbGroup *group_for(WbRx *rx, uint32_t seq)
{
    unsigned k = rx->cfg.group;
    uint32_t index = (seq - 1) / k;
    uint32_t base = 1 + index * k;
    WbGroup *g = &rx->blocks[index % (WB_WINDOW / 2 + 1)];
    if (g->base != base) {
        memset(g, 0, sizeof *g);
        g->base = base;
    }
    return g;
}

static bool recover(WbRx *rx, WbGroup *g, uint64_t now)
{
    unsigned missing = ((1u << rx->cfg.group) - 1) & ~g->seen;
    if (!rx->next || !g->parity || !missing || (missing & (missing - 1)))
        return true;
    if (!g->lengths || g->lengths > g->width)
        return invalid(rx);
    for (unsigned i = g->lengths; i < g->width; i++)
        if (g->bytes[i])
            return invalid(rx);
    uint32_t seq = g->base;
    while ((missing >>= 1))
        seq++;
    if (!in_window(rx, seq, now, false))
        return false;
    save(&rx->slots[seq % WB_WINDOW], seq, g->bytes, g->lengths);
    g->seen = (uint8_t)((1u << rx->cfg.group) - 1);
    rx->recovered++;
    mark(rx, seq, now, true);
    return true;
}

static bool parity_in_range(WbRx *rx, uint32_t base, size_t len)
{
    unsigned k = rx->cfg.group;
    if (!k || (base - 1) % k || base > UINT32_MAX - (k - 1) || len < 3)
        return invalid(rx);
    if (rx->next && (base + (k - 1) < rx->next ||
        (base >= rx->next && base - rx->next >= WB_WINDOW))) {
        rx->outside++;
        return false;
    }
    return true;
}

static bool parity_in(WbRx *rx, uint64_t now, uint32_t base,
                      const uint8_t *p, size_t len)
{
    if (!parity_in_range(rx, base, len))
        return false;
    // XOR of lengths <= 1182 cannot set bits above bit 10.
    if (p[0] > 7)
        return invalid(rx);
    WbGroup *g = group_for(rx, base);
    if (g->parity)
        return false;
    if (g->width > len - 2)
        return invalid(rx);
    uint16_t width = g->width;
    g->parity = true;
    g->lengths ^= (uint16_t)((p[0] << 8) | p[1]);
    mix(g, p + 2, (uint16_t)(len - 2));
    if (recover(rx, g, now))
        return true;
    // Undo rejected parity so a valid replacement can still repair the block.
    mix(g, p + 2, (uint16_t)(len - 2));
    g->lengths ^= (uint16_t)((p[0] << 8) | p[1]);
    g->width = width;
    g->parity = false;
    return false;
}

static void start(WbRx *rx, uint32_t seq, uint64_t now)
{
    // Reserve earlier members of the first parity group for recovery.
    unsigned offset = rx->cfg.group ? (seq - 1) % rx->cfg.group : 0;
    rx->next = seq - offset;
    rx->scheduled_us = rx->target_us;
    rx->due = now + rx->target_us - min32(rx->target_us, offset * rx->cfg.period_us);
}

static void reserve_retry(WbRx *rx, uint32_t seq, uint64_t now)
{
    // Leave room for feedback and one retry or parity, without moving an expired head.
    if (!rx->highest || seq <= rx->highest ||
        seq - rx->highest < 2 || rx->next >= seq)
        return;
    uint32_t reserve = rx->cfg.retry ? retry_reserve(rx->cfg, seq - rx->highest >= 3) : 0;
    // Parity for a group's first member comes (K-1)T later, with its own jitter.
    uint32_t parity = rx->cfg.group ? min32(rx->cfg.budget_us,
        (rx->cfg.group - 1) * rx->cfg.period_us + jitter_target(rx)) : 0;
    if (reserve < parity)
        reserve = parity;
    if (rx->target_us < reserve)
        rx->target_us = reserve;
    if (now < rx->due && rx->scheduled_us < reserve) {
        rx->due += reserve - rx->scheduled_us;
        rx->scheduled_us = reserve;
    }
}

static bool data_in(WbRx *rx, uint64_t now, uint32_t seq,
                    const uint8_t *p, size_t len)
{
    if (!valid_size(len, rx->cfg.group))
        return invalid(rx);
    if (!rx->next)
        start(rx, seq, now);
    if (!in_window(rx, seq, now, true))
        return false;
    reserve_retry(rx, seq, now);
    WbData *d = &rx->slots[seq % WB_WINDOW];
    save(d, seq, p, len);
    mark(rx, seq, now, false);
    if (rx->cfg.group) {
        WbGroup *g = group_for(rx, seq);
        if (g->parity && len > g->width) {
            rx->invalid++;
            g->seen = (uint8_t)((1u << rx->cfg.group) - 1);
            return true;
        }
        add_data(g, d);
        recover(rx, g, now);
    }
    return true;
}

bool wb_receive(WbRx *rx, uint64_t now, const void *wire, size_t len)
{
    const uint8_t *p = wire;
    if (expired(rx, now) || !header_ok(p, len, rx->cfg.session) ||
        !wb_get32(p + 4) || wb_get32(p + 8))
        return invalid(rx);
    uint32_t seq = wb_get32(p + 4), period = rx->cfg.period_us;
    // Parity leaves after its group's last DATA: date it by that number.
    uint32_t last = seq;
    if (p[3] == WB_XOR && rx->cfg.group && seq <= UINT32_MAX - rx->cfg.group)
        last = seq + rx->cfg.group - 1;
    rx->batched = now - rx->batch_us < period / 2 || // XOR too
                  (rx->batch_seq && last > rx->batch_seq &&
                   now - rx->batch_from_us <
                       (uint64_t)(last - rx->batch_seq) * period / 2);
    if (!rx->batched) {
        rx->batch_from_us = now;
        rx->batch_seq = last;
    }
    rx->batch_us = now;
    if (p[3] == WB_DATA)
        return data_in(rx, now, seq, p + WB_V2_HEADER, len - WB_V2_HEADER);
    if (p[3] == WB_XOR)
        return parity_in(rx, now, seq, p + WB_V2_HEADER, len - WB_V2_HEADER);
    return invalid(rx);
}

enum WbResult wb_play(WbRx *rx, uint64_t now, WbData *out)
{
    if (expired(rx, now))
        return WB_CLOSED;
    if (!rx->next || now < rx->due)
        return WB_WAIT;
    uint32_t seq = rx->next++;
    WbData *d = &rx->slots[seq % WB_WINDOW];
    out->seq = seq;
    out->len = 0;
    if (d->seq == seq)
        save(out, seq, d->bytes, d->len);
    else
        rx->gaps++;
    d->seq = 0;
    rx->due += rx->cfg.period_us + rx->target_us;
    rx->due -= rx->scheduled_us;
    rx->scheduled_us = rx->target_us;
    if (rx->resume_us) {
        rx->due = rx->resume_us;
        rx->resume_us = 0;
    }
    if (!rx->next)
        rx->cfg.session = 0;
    return out->len ? WB_PLAY : WB_GAP;
}
