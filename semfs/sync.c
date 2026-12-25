#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 hides some of it without XSI
#include "sync.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

enum {
    RETRY_US = 1000000,       // between dials of one peer
    HANDSHAKE_US = 5000000,   // to connect and prove the key, as dialer
    PENDING_US = 2000000,     // the same, as listener
    BEAT_US = 5000000,        // heartbeat of an idle link
    BEAT_MIN_US = 100000,     // between heartbeats while things change
    SILENCE_US = 60000000,    // then the connection is dead
    STAGING_FLUSH_US = 50000, // between flushes while a session stages
    PASS_RECORDS = 1024,      // per link and pass, so 9P clients get a turn
    PASS_FRAMES = 4
};

static void put_be(uint8_t *p, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++)
        p[i] = (uint8_t)(value >> (8 * (bytes - 1 - i)));
}

static uint64_t get_be(const uint8_t *p, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; i++)
        value = value << 8 | p[i];
    return value;
}

// No fallback: a guessable nonce could repeat a key.
static bool random_bytes(uint8_t *out, size_t len)
{
#ifdef _WIN32
    return os_random(out, len);
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return false;
    bool ok = read(fd, out, len) == (ssize_t)len;
    close(fd);
    return ok;
#endif
}

static bool would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static bool prepare_socket(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0), one = 1;
    // Best effort: without it small records only wait for the last ACK.
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// Bytes read; 0: none yet, -1: closed or failed.
static ssize_t stream_read(SfStream *stream, uint8_t *out, size_t room,
                           uint64_t now)
{
    ssize_t got = recv(stream->fd, out, room, 0);
    if (got > 0)
        stream->since = now;
    return got > 0 ? got : got < 0 && would_block() ? 0 : -1;
}

// Sends out[*off, *len) as far as the socket takes it.
static bool stream_write(SfStream *stream, const uint8_t *out, size_t *off,
                         size_t *len)
{
    while (*off < *len) {
        ssize_t sent = send(stream->fd, out + *off, *len - *off, 0);
        if (sent < 0)
            return would_block();
        *off += (size_t)sent;
    }
    *off = *len = 0;
    return true;
}

// buf holds the payload behind SF_SYNC_HEAD free bytes; returns the size on
// the wire, 0 if the key is used up.
static size_t frame_seal(SfAuthKey *key, uint8_t *buf, size_t len)
{
    put_be(buf, len, SF_SYNC_HEAD);
    return sf_auth_seal(key, buf + SF_SYNC_HEAD, len, buf + SF_SYNC_HEAD + len)
               ? len + SF_SYNC_OVERHEAD
               : 0;
}

// 1: a frame opened at buf (*len payload bytes behind the head), 0: more
// bytes needed, -1: forged, damaged or too long for max.
static int frame_open(SfAuthKey *key, uint8_t *buf, size_t have, size_t max,
                      size_t *len)
{
    if (have < SF_SYNC_HEAD)
        return 0;
    uint64_t body = get_be(buf, SF_SYNC_HEAD);
    if (!body || body > max)
        return -1;
    if (have < body + SF_SYNC_OVERHEAD)
        return 0;
    *len = (size_t)body;
    return sf_auth_open(key, buf + SF_SYNC_HEAD, *len,
                        buf + SF_SYNC_HEAD + body)
               ? 1
               : -1;
}

static uint64_t vector_get(const SfVector *v, uint32_t origin)
{
    for (uint32_t i = 0; i < v->count; i++)
        if (v->origin[i] == origin)
            return v->oseq[i];
    return 0;
}

static void vector_raise(SfVector *v, uint32_t origin, uint64_t oseq)
{
    uint32_t i = 0;
    while (i < v->count && v->origin[i] != origin)
        i++;
    if (i == SF_INDEX_ORIGINS_MAX)
        return; // unknown to us: only costs a duplicate
    if (i == v->count) {
        v->origin[v->count++] = origin;
        v->oseq[i] = 0;
    }
    if (oseq > v->oseq[i])
        v->oseq[i] = oseq;
}

static bool vector_covers(const SfVector *v, const SfVector *other)
{
    for (uint32_t i = 0; i < other->count; i++)
        if (vector_get(v, other->origin[i]) < other->oseq[i])
            return false;
    return true;
}

// A peer holds write oseq of our own origin, which our WAL lacks: it was
// restored from an older copy. New writes would reuse those dots, and peers
// would drop them as duplicates, so refuse local writes from now on.
static void check_self(SfSync *sync, uint32_t origin, uint64_t oseq)
{
    SfIndex *index = sync->index;
    uint64_t have = sf_index_vv(index, origin);
    if (sync->self_behind || !origin || origin != index->self || oseq <= have)
        return;
    sync->self_behind = true;
    index->frozen = true;
    fprintf(stderr, "semfsd: a peer holds write %" PRIu64 " of this node, "
                    "whose WAL ends at %" PRIu64 " (restored from an older "
                    "copy?); local writes are refused\n",
            oseq, have);
}

// H = min over known nodes of a snapshot lamport whose writes we all hold:
// no write still in flight can be stamped <= H, so a tombstone <= H can no
// longer lose to anything (Wuu & Bernstein 1984 matrix-clock stability).
static void update_horizon(SfSync *sync)
{
    SfIndex *index = sync->index;
    uint64_t horizon = index->lamport;
    for (unsigned i = 0; i < sync->link_count; i++)
        if (!sync->links[i].heard)
            horizon = 0;
    for (unsigned i = 0; i < sync->member_count; i++) {
        const SfMember *m = &sync->members[i];
        if (sf_index_retired(index, m->origin, NULL))
            continue; // checked below: it writes nothing past its cut
        uint64_t bound = sf_index_vv(index, m->origin) >= m->n ? m->lamport : 0;
        if (bound < horizon)
            horizon = bound;
    }
    for (uint32_t i = 0; i < index->origin_count; i++) {
        uint32_t origin = index->origins[i];
        uint64_t last = 0;
        if (sf_index_retired(index, origin, &last)) {
            if (index->vv[i] < last)
                horizon = 0; // its last writes are still on the way
            continue;
        }
        bool known = !origin || origin == index->self;
        for (unsigned j = 0; !known && j < sync->member_count; j++)
            known = sync->members[j].origin == origin;
        if (!known)
            horizon = 0; // a writer we never heard from may still be behind
    }
    index->gc_candidate = horizon;
}

static void merge_member(SfSync *sync, uint32_t origin, uint64_t n,
                         uint64_t lamport)
{
    check_self(sync, origin, n);
    if (!origin || origin == sync->index->self)
        return;
    SfMember *m = NULL;
    for (unsigned i = 0; !m && i < sync->member_count; i++)
        if (sync->members[i].origin == origin)
            m = &sync->members[i];
    if (!m) {
        if (sync->member_count == SF_INDEX_ORIGINS_MAX)
            return; // horizon stays 0 for writers we cannot track
        m = &sync->members[sync->member_count++];
        *m = (SfMember){origin, n, lamport};
    } else if (n > m->n || (n == m->n && lamport > m->lamport)) {
        m->n = n; // snapshots only grow: keep the newest
        m->lamport = lamport;
    } else {
        return;
    }
    sync->member_changes++;
}

// Nothing reaches a peer before it is on disk: a crash must never take back
// a dot or a lamport value a peer has already seen.
static bool make_durable(SfSync *sync, uint64_t now)
{
    SfWal *wal = sync->wal;
    if (wal->next_seq == UINT64_MAX)
        return false; // a flush failed: no real tip
    uint64_t last = wal->next_seq - 1;
    if (last <= sync->durable_seq)
        return true;
    if (wal->synced_end < wal->valid_end) {
        bool staging = sf_index_sessions_active(sync->index);
        if (staging && now < sync->next_durable)
            return false;
        if (!sf_wal_sync(wal))
            return false;
        if (staging)
            sync->next_durable = now + STAGING_FLUSH_US;
    } // else a local commit just flushed it
    sync->durable_seq = last;
    return true;
}

// Changes whenever a heartbeat would say something new: every term only grows.
static uint64_t beat_mark(const SfSync *sync)
{
    return sync->index->lamport + sync->wal->next_seq + sync->member_changes;
}

// 'V' payload: position of the heartbeat it answers (0: none), our vector.
static size_t encode_vector(const SfSync *sync, uint64_t position, uint8_t *p)
{
    const SfIndex *index = sync->index;
    p[0] = 'V';
    put_be(p + 1, position, 8);
    p[9] = 0;
    p[10] = (uint8_t)index->origin_count;
    size_t len = 11;
    for (uint32_t i = 0; i < index->origin_count; i++, len += SF_SYNC_MEMBER) {
        put_be(p + len, index->origins[i], 4);
        put_be(p + len + 4, index->vv[i], 8);
        put_be(p + len + 12, 0, 8);
    }
    return len;
}

// 'H' payload: next record we offer, whether that is all, membership gossip.
static size_t encode_heartbeat(const SfSync *sync, uint64_t position,
                               bool all, uint8_t *p)
{
    const SfIndex *index = sync->index;
    p[0] = 'H';
    put_be(p + 1, position, 8);
    p[9] = all;
    // Our own snapshot is exact: every later write of ours is stamped above it.
    put_be(p + 11, index->self, 4);
    put_be(p + 15, sf_index_vv(index, index->self), 8);
    put_be(p + 23, index->lamport, 8);
    size_t len = 11 + SF_SYNC_MEMBER;
    for (unsigned i = 0; i < sync->member_count; i++, len += SF_SYNC_MEMBER) {
        put_be(p + len, sync->members[i].origin, 4);
        put_be(p + len + 4, sync->members[i].n, 8);
        put_be(p + len + 12, sync->members[i].lamport, 8);
    }
    p[10] = (uint8_t)(1 + sync->member_count);
    return len;
}

static bool small_valid(const uint8_t *p, size_t len, char type)
{
    return len >= 11 && p[0] == type &&
           len == 11 + (size_t)p[10] * SF_SYNC_MEMBER;
}

// ---- our log to a peer ----

static void out_close(SfLink *link, uint64_t now)
{
    if (link->out.fd >= 0)
        close(link->out.fd);
    link->out.fd = -1;
    sf_auth_wipe(&link->out.auth, sizeof link->out.auth);
    link->state = SF_DIAL;
    link->retry = now + RETRY_US;
    link->small_len = link->tx_off = link->tx_len = 0;
}

static void out_dial(SfSync *sync, SfLink *link, uint64_t now)
{
    link->retry = now + RETRY_US;
    memcpy(link->hello, "SFS\3", 4);
    put_be(link->hello + 4, sync->session, 4);
    put_be(link->hello + 8, link->session, 4);
    put_be(link->hello + 12, SF_WAL_FORMAT, 4);
    if (!random_bytes(link->hello + 16, SF_SYNC_NONCE))
        return;
    int fd = socket(link->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    if (!prepare_socket(fd) ||
        (connect(fd, (const struct sockaddr *)&link->addr, link->addr_len) < 0 &&
         errno != EINPROGRESS)) {
        close(fd);
        return;
    }
    link->out.fd = fd;
    link->out.since = now;
    link->state = SF_WAIT_NONCE;
    link->told_tip = link->sent = false;
    memcpy(link->tx, link->hello, sizeof link->hello);
    link->tx_len = sizeof link->hello;
}

// The peer's vector: at the start of a stream it decides where to begin.
static bool out_vector(SfSync *sync, SfLink *link, const uint8_t *p, size_t len)
{
    if (!small_valid(p, len, 'V'))
        return false;
    uint64_t position = get_be(p + 1, 8);
    SfVector has;
    memset(&has, 0, sizeof has);
    for (size_t at = 11; at < len; at += SF_SYNC_MEMBER) {
        uint32_t origin = (uint32_t)get_be(p + at, 4);
        uint64_t oseq = get_be(p + at + 4, 8);
        check_self(sync, origin, oseq);
        vector_raise(&has, origin, oseq);
    }
    if (link->state == SF_STREAMING) {
        if (position > link->next_seq)
            return false;
        for (uint32_t i = 0; i < has.count; i++)
            vector_raise(&link->has, has.origin[i], has.oseq[i]);
        if (position >= link->base_seq) {
            link->base_seq = position;
            link->base = has;
        }
        return true;
    }
    // Skip what the peer has: all of our log, or the part it acknowledged
    // earlier. Otherwise read it from the start; records the peer holds are
    // passed over without being sent.
    const SfIndex *index = sync->index;
    bool all = true;
    for (uint32_t i = 0; all && i < index->origin_count; i++)
        all = vector_get(&has, index->origins[i]) >= index->vv[i];
    link->has = has;
    if (all)
        link->next_seq = sync->wal->next_seq;
    else if (link->base_seq && vector_covers(&has, &link->base))
        link->next_seq = link->base_seq;
    else
        link->next_seq = 1;
    if (all || link->next_seq == 1) {
        link->base_seq = 0;
        link->base.count = 0;
    }
    link->state = SF_STREAMING;
    link->beat_at = 0;
    link->tx[SF_SYNC_HEAD] = 'K';
    link->tx_len = frame_seal(&link->out.auth.tx, link->tx, 1);
    link->told_dial = false;
    return link->tx_len > 0;
}

static bool out_read(SfSync *sync, SfLink *link, uint64_t now)
{
    for (;;) {
        size_t want = link->state == SF_WAIT_NONCE ? SF_SYNC_NONCE
                                                   : sizeof link->small;
        ssize_t got = stream_read(&link->out, link->small + link->small_len,
                                  want - link->small_len, now);
        if (got <= 0)
            return got == 0;
        link->small_len += (size_t)got;
        if (link->state == SF_WAIT_NONCE) {
            if (link->small_len < SF_SYNC_NONCE)
                continue;
            uint8_t transcript[SF_SYNC_HELLO + SF_SYNC_NONCE];
            memcpy(transcript, link->hello, SF_SYNC_HELLO);
            memcpy(transcript + SF_SYNC_HELLO, link->small, SF_SYNC_NONCE);
            if (!sf_auth_init(&link->out.auth, sync->key, sync->key_len,
                              transcript, sizeof transcript, true))
                return false;
            link->state = SF_WAIT_VECTOR;
            link->small_len = 0;
            continue;
        }
        size_t len = 0;
        int opened;
        while ((opened = frame_open(&link->out.auth.rx, link->small,
                                    link->small_len, SF_SYNC_SMALL, &len)) > 0) {
            if (!out_vector(sync, link, link->small + SF_SYNC_HEAD, len))
                return false;
            len += SF_SYNC_OVERHEAD;
            memmove(link->small, link->small + len, link->small_len - len);
            link->small_len -= len;
        }
        if (opened < 0)
            return false;
    }
}

// Fills tx with the next records the peer lacks. False: the WAL failed.
static bool out_records(SfSync *sync, SfLink *link, uint64_t now,
                        unsigned *budget)
{
    SfWal *wal = sync->wal;
    uint8_t *payload = link->tx + SF_SYNC_HEAD;
    size_t len = 1;
    static uint8_t record[SF_WAL_RECORD_MAX];
    payload[0] = 'R';
    while (*budget && link->next_seq < wal->next_seq) {
        size_t size = 0;
        if (!sf_wal_read(wal, link->next_seq, record, sizeof record, &size)) {
            if (!sync->told_read)
                fprintf(stderr, "semfsd: cannot read record %" PRIu64
                                " of the WAL; peers do not get it or any "
                                "later one\n",
                        link->next_seq);
            sync->told_read = true;
            return false;
        }
        SfStamp stamp;
        sf_wal_record_stamp(record, &stamp);
        // The dot decides. IDENT has write count 0; HORIZON is a node's own.
        if (record[5] != SF_WAL_HORIZON &&
            vector_get(&link->has, stamp.origin) < stamp.oseq) {
            if (len + 4 + size > SF_SYNC_PAYLOAD)
                break;
            if (link->next_seq > sync->durable_seq && !make_durable(sync, now))
                break;
            if (!link->sent) {
                // All before it was passed over: the next connection starts
                // here, also when the peer refuses this record every time.
                link->sent = true;
                link->base_seq = link->next_seq;
                link->base = link->has;
            }
            put_be(payload + len, size, 4);
            memcpy(payload + len + 4, record, size);
            len += 4 + size;
            sync->records_sent++;
            vector_raise(&link->has, stamp.origin, stamp.oseq);
        }
        link->next_seq++;
        --*budget;
    }
    if (len > 1)
        link->tx_len = frame_seal(&link->out.auth.tx, link->tx, len);
    return len == 1 || link->tx_len;
}

static bool out_beat(SfSync *sync, SfLink *link, uint64_t now)
{
    uint64_t mark = beat_mark(sync);
    bool all = link->next_seq == sync->wal->next_seq;
    uint64_t wait = (all && !link->told_tip) || !link->beat_at ? 0
                    : mark != link->beat_mark               ? BEAT_MIN_US
                                                            : BEAT_US;
    if (now - link->beat_at < wait || !make_durable(sync, now))
        return true;
    size_t len = encode_heartbeat(sync, link->next_seq, all,
                                  link->tx + SF_SYNC_HEAD);
    link->tx_len = frame_seal(&link->out.auth.tx, link->tx, len);
    link->beat_at = now;
    link->beat_mark = mark;
    link->told_tip |= all;
    return link->tx_len > 0;
}

static bool out_step(SfSync *sync, SfLink *link, uint64_t now)
{
    if (link->state == SF_WAIT_NONCE && link->tx_len) { // still connecting
        int error = 0;
        socklen_t size = sizeof error;
        struct pollfd ready = {link->out.fd, POLLOUT, 0};
        if (getsockopt(link->out.fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 ||
            error)
            return false;
        if (poll(&ready, 1, 0) <= 0)
            return now - link->out.since < HANDSHAKE_US;
        if (ready.revents & (POLLERR | POLLNVAL))
            return false;
    }
    size_t before = link->tx_off;
    bool waited = link->tx_len != 0;
    if (!stream_write(&link->out, link->tx, &link->tx_off, &link->tx_len) ||
        !out_read(sync, link, now))
        return false;
    // The socket was full and took more: the peer is reading.
    if (waited && link->tx_off != before)
        link->out.since = now;
    if (now - link->out.since >
        (link->state == SF_STREAMING ? SILENCE_US : HANDSHAKE_US))
        return false;
    if (link->state != SF_STREAMING)
        return true;
    unsigned budget = PASS_RECORDS;
    for (unsigned i = 0; i < PASS_FRAMES; i++) {
        if (!stream_write(&link->out, link->tx, &link->tx_off, &link->tx_len))
            return false;
        if (link->tx_len)
            return true; // poll says when there is room
        // Now and then also between records: the answer shows that a peer
        // that takes everything at once is still there.
        if (now - link->beat_at >= BEAT_US && !out_beat(sync, link, now))
            return false;
        if (!link->tx_len && !out_records(sync, link, now, &budget))
            return false;
        if (!link->tx_len && !out_beat(sync, link, now))
            return false;
        if (!link->tx_len)
            break;
    }
    if (link->tx_len &&
        !stream_write(&link->out, link->tx, &link->tx_off, &link->tx_len))
        return false;
    if (!link->tx_len && link->next_seq <= sync->durable_seq)
        sync->busy = true;
    return true;
}

// ---- a peer's log to us ----

static void in_close(SfLink *link)
{
    if (link->in.fd >= 0)
        close(link->in.fd);
    link->in.fd = -1;
    sf_auth_wipe(&link->in.auth, sizeof link->in.auth);
    link->rx_len = link->reply_off = link->reply_len = 0;
}

static bool in_record(SfSync *sync, SfLink *link, const uint8_t *record,
                      size_t len)
{
    unsigned op = 0;
    SfStamp stamp = {0, 0, 0};
    bool parsed = sf_wal_parse_record(record, len, &op, NULL, NULL, NULL, NULL,
                                      NULL);
    if (parsed)
        sf_wal_record_stamp(record, &stamp);
    if (parsed && sf_index_commit_remote(sync->index, sync->wal, record, len) !=
                      SF_INDEX_REMOTE_REJECTED) {
        // It has every write of that origin up to this one: no echo.
        if (op != SF_WAL_IDENT && op != SF_WAL_HORIZON)
            vector_raise(&link->has, stamp.origin, stamp.oseq);
        return true;
    }
    // The peer offers it again on every new connection: one line per record.
    if (!link->told_bad || stamp.origin != link->bad_origin ||
        stamp.oseq != link->bad_oseq) {
        link->told_bad = true;
        link->bad_origin = stamp.origin;
        link->bad_oseq = stamp.oseq;
        fprintf(stderr, "semfsd: rejected record %" PRIu64 " of origin %" PRIu32
                        " from peer session %" PRIu32 "%s\n",
                stamp.oseq, stamp.origin, link->session,
                parsed ? "" : " (unparseable)");
        check_self(sync, stamp.origin, stamp.oseq);
    }
    return false;
}

static bool in_heartbeat(SfSync *sync, SfLink *link, const uint8_t *p,
                         size_t len)
{
    if (!small_valid(p, len, 'H'))
        return false;
    for (size_t at = 11; at < len; at += SF_SYNC_MEMBER)
        merge_member(sync, (uint32_t)get_be(p + at, 4), get_be(p + at + 4, 8),
                     get_be(p + at + 12, 8));
    link->heard = true;
    if (p[9])
        link->caught_up = true;
    update_horizon(sync);
    // A fresh node writes once caught up with every peer: its stamps then
    // exceed any tombstone horizon those peers relied on.
    bool all = sync->index->frozen && !sync->self_behind;
    for (unsigned i = 0; all && i < sync->link_count; i++)
        all = sync->links[i].caught_up;
    if (all) {
        sync->index->frozen = false;
        // A write of its own marks it as caught up: after a restart it
        // writes again even while a peer is away.
        (void)sf_index_commit(sync->index, sync->wal, SF_WAL_NOOP, NULL, 0,
                              NULL, 0, NULL);
    }
    if (link->reply_len)
        return true; // the peer is not reading; the next one tells it
    size_t size = encode_vector(sync, get_be(p + 1, 8),
                                link->reply + SF_SYNC_HEAD);
    link->reply_len = frame_seal(&link->in.auth.tx, link->reply, size);
    return link->reply_len > 0;
}

static bool in_frame(SfSync *sync, SfLink *link, const uint8_t *p, size_t len)
{
    if (p[0] == 'H')
        return in_heartbeat(sync, link, p, len);
    if (p[0] != 'R')
        return false;
    bool ok = true;
    for (size_t at = 1; ok && at < len;) {
        uint64_t size = len - at >= 4 ? get_be(p + at, 4) : 0;
        ok = size && size <= len - at - 4 &&
             in_record(sync, link, p + at + 4, (size_t)size);
        at += 4 + (size_t)size;
    }
    update_horizon(sync);
    if (!sync->told_retired &&
        sf_index_retired(sync->index, sync->index->self, NULL)) {
        sync->told_retired = true; // rejoin with a new WAL
        fprintf(stderr, "semfsd: this node was retired by a peer; "
                        "local writes are refused\n");
    }
    return ok;
}

static bool in_step(SfSync *sync, SfLink *link, uint64_t now)
{
    ssize_t got = 1;
    for (unsigned pass = 0; pass < PASS_FRAMES && got > 0; pass++) {
        got = stream_read(&link->in, link->rx + link->rx_len,
                          sizeof link->rx - link->rx_len, now);
        if (got < 0)
            return false;
        link->rx_len += (size_t)got;
        size_t at = 0, len = 0;
        int opened;
        while ((opened = frame_open(&link->in.auth.rx, link->rx + at,
                                    link->rx_len - at, SF_SYNC_PAYLOAD,
                                    &len)) > 0) {
            if (!in_frame(sync, link, link->rx + at + SF_SYNC_HEAD, len))
                return false;
            at += len + SF_SYNC_OVERHEAD;
        }
        if (opened < 0)
            return false;
        memmove(link->rx, link->rx + at, link->rx_len - at);
        link->rx_len -= at;
    }
    return stream_write(&link->in, link->reply, &link->reply_off,
                        &link->reply_len) &&
           now - link->in.since <= SILENCE_US;
}

// ---- connections that have not proven the key ----

static void pending_close(SfPending *p)
{
    if (p->stream.fd >= 0)
        close(p->stream.fd);
    sf_auth_wipe(&p->stream.auth, sizeof p->stream.auth);
    p->stream.fd = -1;
    p->link = NULL;
    p->in_len = 0;
}

static void pending_accept(SfSync *sync, uint64_t now)
{
    int fd;
    while ((fd = accept(sync->listen_fd, NULL, NULL)) >= 0) {
        if (!prepare_socket(fd)) {
            close(fd);
            continue;
        }
        // Full: the oldest goes, so strangers cannot hold every place.
        SfPending *p = &sync->pending[0];
        for (unsigned i = 0; i < SF_SYNC_PENDING; i++) {
            SfPending *q = &sync->pending[i];
            if (q->stream.fd < 0) {
                p = q;
                break;
            }
            if (q->stream.since < p->stream.since)
                p = q;
        }
        pending_close(p);
        p->stream.fd = fd;
        p->stream.since = now;
    }
}

// Answers a hello with our nonce and, sealed, what we hold.
static bool pending_hello(SfSync *sync, SfPending *p)
{
    if (memcmp(p->in, "SFS\3", 4) || get_be(p->in + 8, 4) != sync->session)
        return false;
    for (unsigned i = 0; i < sync->link_count; i++)
        if (sync->links[i].session == get_be(p->in + 4, 4))
            p->link = &sync->links[i];
    if (!p->link)
        return false;
    uint32_t format = (uint32_t)get_be(p->in + 12, 4);
    if (format != SF_WAL_FORMAT) {
        if (!p->link->told_format)
            fprintf(stderr, "semfsd: peer session %" PRIu32 " uses WAL format %"
                            PRIu32 ", this node %u: not syncing; run the same "
                            "format on both\n",
                    p->link->session, format, (unsigned)SF_WAL_FORMAT);
        p->link->told_format = true;
        return false;
    }
    uint8_t transcript[SF_SYNC_HELLO + SF_SYNC_NONCE];
    uint8_t out[SF_SYNC_NONCE + SF_SYNC_OVERHEAD + SF_SYNC_SMALL];
    memcpy(transcript, p->in, SF_SYNC_HELLO);
    if (!random_bytes(transcript + SF_SYNC_HELLO, SF_SYNC_NONCE) ||
        !sf_auth_init(&p->stream.auth, sync->key, sync->key_len, transcript,
                      sizeof transcript, false))
        return false;
    memcpy(out, transcript + SF_SYNC_HELLO, SF_SYNC_NONCE);
    size_t len = encode_vector(sync, 0, out + SF_SYNC_NONCE + SF_SYNC_HEAD);
    len = SF_SYNC_NONCE +
          frame_seal(&p->stream.auth.tx, out + SF_SYNC_NONCE, len);
    // A new socket's buffer takes these few hundred bytes whole.
    return send(p->stream.fd, out, len, 0) == (ssize_t)len;
}

static bool pending_step(SfSync *sync, SfPending *p, uint64_t now)
{
    for (;;) {
        // Exactly one message at a time: what follows belongs to the link.
        size_t want = p->link ? SF_SYNC_OVERHEAD + 1 : SF_SYNC_HELLO;
        ssize_t got = recv(p->stream.fd, p->in + p->in_len, want - p->in_len, 0);
        if (got < 0 && would_block())
            return now - p->stream.since < PENDING_US;
        if (got <= 0)
            return false;
        p->in_len += (size_t)got;
        if (p->in_len < want)
            continue;
        p->in_len = 0;
        if (!p->link) {
            if (!pending_hello(sync, p))
                return false;
            continue;
        }
        size_t len = 0;
        if (frame_open(&p->stream.auth.rx, p->in, want, 1, &len) != 1 ||
            p->in[SF_SYNC_HEAD] != 'K')
            return false;
        SfLink *link = p->link;
        in_close(link); // the peer came back before the old one timed out
        link->in = p->stream;
        link->in.since = now;
        link->told_format = false;
        link->retry = 0; // it is up: no need to wait with our own dial
        p->stream.fd = -1;
        return false; // done here; the link owns the socket
    }
}

// ---- whole node ----

// Raw key bytes; owner-only like ssh keys, so a readable key fails closed.
static bool load_key(SfSync *sync, const char *path)
{
    int fd = path ? open(path, O_RDONLY) : -1;
    if (fd < 0) {
        fprintf(stderr, "semfsd: cannot open the sync key: %s\n",
                path ? strerror(errno) : "none given");
        return false;
    }
    struct stat st;
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              !(st.st_mode & 077);
    ssize_t got = ok ? read(fd, sync->key, sizeof sync->key) : -1;
    close(fd);
    if (!ok)
        fprintf(stderr, "semfsd: sync key must be a regular file, mode 0600\n");
    else if (got < SF_AUTH_KEY_MIN)
        fprintf(stderr, "semfsd: sync key needs >= %d bytes\n",
                SF_AUTH_KEY_MIN);
    if (got < SF_AUTH_KEY_MIN)
        return false;
    sync->key_len = (size_t)got;
    return true;
}

static bool open_listener(SfSync *sync, int family, uint16_t port)
{
    struct sockaddr_storage local;
    socklen_t len;
    memset(&local, 0, sizeof local);
    if (family == AF_INET6) {
        struct sockaddr_in6 v6;
        memset(&v6, 0, sizeof v6);
        v6.sin6_family = AF_INET6;
        v6.sin6_port = htons(port);
        v6.sin6_addr = in6addr_any;
        memcpy(&local, &v6, len = sizeof v6);
    } else {
        struct sockaddr_in v4;
        memset(&v4, 0, sizeof v4);
        v4.sin_family = AF_INET;
        v4.sin_port = htons(port);
        v4.sin_addr.s_addr = htonl(INADDR_ANY);
        memcpy(&local, &v4, len = sizeof v4);
    }
    int fd = socket(family, SOCK_STREAM, 0), one = 1;
    sync->listen_fd = fd;
    if (fd >= 0 &&
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0 &&
        bind(fd, (const struct sockaddr *)&local, len) == 0 &&
        listen(fd, SF_SYNC_PENDING) == 0 && prepare_socket(fd))
        return true;
    fprintf(stderr, "semfsd: sync port %u: %s\n", (unsigned)port,
            strerror(errno));
    return false;
}

bool sf_sync_open(SfSync *sync, const SfSyncOptions *options, SfWal *wal,
                  SfIndex *index)
{
    memset(sync, 0, sizeof *sync);
    sync->wal = wal;
    sync->index = index;
    sync->session = options->session;
    sync->listen_fd = -1;
    for (unsigned i = 0; i < SF_SYNC_PEERS_MAX; i++)
        sync->links[i].out.fd = sync->links[i].in.fd = -1;
    for (unsigned i = 0; i < SF_SYNC_PENDING; i++)
        sync->pending[i].stream.fd = -1;
    sync->on = true; // close undoes the rest from here
    uint8_t probe[1];
    if (!options->peer_count || options->peer_count > SF_SYNC_PEERS_MAX ||
        !load_key(sync, options->key_path))
        return false;
    if (!random_bytes(probe, sizeof probe)) {
        fprintf(stderr, "semfsd: no random numbers from the system\n");
        return false;
    }
    // Announce our origin from the first heartbeat; a node that has not
    // written yet does so only after catching up, so its stamps are never
    // below a horizon its peers already collected at. A killed run may have
    // left records that are read back but not on disk: sync them before they
    // count as durable.
    index->gc_candidate = 0;
    if (!sf_index_ensure_self(index, wal) || !sf_wal_sync(wal) ||
        !open_listener(sync, options->peers[0].addr.ss_family, options->port))
        return false;
    // A log of ours from before stamps starts with a v1 record; those merged
    // from a peer are kept as v2.
    uint8_t *first = sync->links[0].rx;
    size_t len = 0;
    index->frozen = !sf_index_vv(index, index->self) &&
                    !(sf_wal_read(wal, 1, first, sizeof sync->links[0].rx,
                                  &len) &&
                      first[4] == 1);
    sync->durable_seq = wal->next_seq - 1;
    sync->link_count = options->peer_count;
    for (unsigned i = 0; i < options->peer_count; i++) {
        SfLink *link = &sync->links[i];
        link->addr = options->peers[i].addr;
        link->addr_len = options->peers[i].addr_len;
        link->session = options->peers[i].session;
    }
    return true;
}

void sf_sync_service(SfSync *sync, uint64_t now)
{
    if (!sync->on)
        return;
    sync->busy = false;
    if (sync->wal->next_seq == UINT64_MAX) { // nothing can be stored or told
        for (unsigned i = 0; i < sync->link_count; i++) {
            in_close(&sync->links[i]);
            out_close(&sync->links[i], now);
        }
        for (unsigned i = 0; i < SF_SYNC_PENDING; i++)
            pending_close(&sync->pending[i]);
        if (sync->listen_fd >= 0)
            close(sync->listen_fd);
        sync->listen_fd = -1;
        return;
    }
    pending_accept(sync, now);
    for (unsigned i = 0; i < SF_SYNC_PENDING; i++)
        if (sync->pending[i].stream.fd >= 0 &&
            !pending_step(sync, &sync->pending[i], now))
            pending_close(&sync->pending[i]);
    for (unsigned i = 0; i < sync->link_count; i++) {
        SfLink *link = &sync->links[i];
        if (link->in.fd >= 0 && !in_step(sync, link, now))
            in_close(link);
        if (link->out.fd < 0) {
            if (now >= link->retry)
                out_dial(sync, link, now);
        } else if (!out_step(sync, link, now)) {
            // Connected, then turned away: worth a line, once.
            if (!link->told_dial && !link->tx_len &&
                (link->state == SF_WAIT_NONCE ||
                 link->state == SF_WAIT_VECTOR)) {
                link->told_dial = true;
                fprintf(stderr, "semfsd: no sync with peer session %" PRIu32
                                ": the handshake failed (another key, version "
                                "or session id there?)\n",
                        link->session);
            }
            out_close(link, now);
        }
    }
}

nfds_t sf_sync_poll(const SfSync *sync, struct pollfd *fds)
{
    nfds_t count = 0;
    if (!sync->on)
        return 0;
    if (sync->listen_fd >= 0)
        fds[count++] = (struct pollfd){sync->listen_fd, POLLIN, 0};
    for (unsigned i = 0; i < SF_SYNC_PENDING; i++)
        if (sync->pending[i].stream.fd >= 0)
            fds[count++] =
                (struct pollfd){sync->pending[i].stream.fd, POLLIN, 0};
    for (unsigned i = 0; i < sync->link_count; i++) {
        const SfLink *link = &sync->links[i];
        short in = link->reply_len ? POLLIN | POLLOUT : POLLIN;
        short out = link->tx_len ? POLLIN | POLLOUT : POLLIN;
        if (link->in.fd >= 0)
            fds[count++] = (struct pollfd){link->in.fd, in, 0};
        if (link->out.fd >= 0)
            fds[count++] = (struct pollfd){link->out.fd, out, 0};
    }
    return count;
}

int sf_sync_timeout(const SfSync *sync)
{
    if (!sync->on || sync->wal->next_seq == UINT64_MAX)
        return 250;
    if (sync->busy)
        return 0;
    uint64_t mark = beat_mark(sync);
    for (unsigned i = 0; i < sync->link_count; i++) {
        const SfLink *link = &sync->links[i];
        if (link->state == SF_STREAMING && !link->tx_len &&
            (link->beat_mark != mark || link->next_seq < sync->wal->next_seq))
            return 10; // a heartbeat or a flush is due soon
    }
    return 250;
}

// Writes in one that the other lacks, counted per origin.
static void count_missing(const SfIndex *index, const SfVector *v,
                          uint64_t *they_lack, uint64_t *we_lack)
{
    *they_lack = *we_lack = 0;
    SfVector ours;
    ours.count = 0;
    for (uint32_t i = 0; i < index->origin_count; i++) {
        uint64_t have = vector_get(v, index->origins[i]);
        vector_raise(&ours, index->origins[i], index->vv[i]);
        if (have < index->vv[i])
            *they_lack += index->vv[i] - have;
    }
    for (uint32_t i = 0; i < v->count; i++) {
        uint64_t have = vector_get(&ours, v->origin[i]);
        if (have < v->oseq[i])
            *we_lack += v->oseq[i] - have;
    }
}

bool sf_sync_status(const SfSync *sync, char *text, size_t cap)
{
    bool ok = true;
    size_t at = 0;
    text[0] = 0;
    for (unsigned i = 0; sync->on && i < sync->link_count; i++) {
        const SfLink *link = &sync->links[i];
        bool out = link->state == SF_STREAMING, in = link->in.fd >= 0;
        uint64_t they_lack, we_lack, unused;
        // base is what the peer acknowledged; has also counts what is sent.
        count_missing(sync->index, &link->base, &they_lack, &unused);
        count_missing(sync->index, &link->has, &unused, &we_lack);
        char state[96];
        if (!out && !in)
            snprintf(state, sizeof state, "not connected");
        else if (!out)
            snprintf(state, sizeof state, "cannot be reached from this node");
        else if (!in)
            snprintf(state, sizeof state, "cannot reach this node");
        else if (they_lack || we_lack)
            snprintf(state, sizeof state, "writes to send: %" PRIu64
                     ", to receive: %" PRIu64, they_lack, we_lack);
        else
            snprintf(state, sizeof state, "in sync");
        ok = ok && out && in && !they_lack && !we_lack;
        int n = snprintf(text + at, cap - at, "peer %" PRIu32 ": %s\n",
                         link->session, state);
        if (n < 0 || (size_t)n >= cap - at)
            return false;
        at += (size_t)n;
    }
    return ok;
}

void sf_sync_close(SfSync *sync)
{
    if (!sync->on)
        return;
    for (unsigned i = 0; i < SF_SYNC_PEERS_MAX; i++) {
        in_close(&sync->links[i]);
        out_close(&sync->links[i], 0);
    }
    for (unsigned i = 0; i < SF_SYNC_PENDING; i++)
        pending_close(&sync->pending[i]);
    if (sync->listen_fd >= 0)
        close(sync->listen_fd);
    sync->listen_fd = -1;
    // Keys must not outlive the daemon in a core dump or swap.
    sf_auth_wipe(sync->key, sizeof sync->key);
    sync->on = false;
}
