#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "sync.h"
#include "transport.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <unistd.h>
#endif

typedef struct {
    uint8_t bytes[SF_SYNC_HEADER + SF_SYNC_CHUNK];
    size_t len;
} Fragment;

typedef struct {
    Fragment items[64];
    unsigned count;
} Inbox;

static Inbox inbox;
static Inbox second_inbox;
static SfSyncRx sync_rx;

static bool collect(void *ctx, const uint8_t *payload, size_t len)
{
    Inbox *box = ctx;
    assert(box->count < 64);
    assert(len <= sizeof box->items[0].bytes);
    Fragment *item = &box->items[box->count++];
    item->len = len;
    memcpy(item->bytes, payload, len);
    return true;
}

static bool refuse(void *ctx, const uint8_t *payload, size_t len)
{
    (void)ctx;
    (void)payload;
    (void)len;
    return false; // a transport that cannot take the payload
}

static SfWal dest; // shared with the packed-payload helper below
static SfIndex dest_index;
static struct {
    uint8_t bytes[2 * (SF_SYNC_HEADER + SF_SYNC_CHUNK)]; // room for bad mixes
    size_t len;
} packed;

// Concatenates frames into one payload and applies it to dest.
static enum SfSyncResult pack(const Fragment *frames, const unsigned *pick,
                              unsigned count)
{
    packed.len = 0;
    for (unsigned i = 0; i < count; i++) {
        const Fragment *frame = &frames[pick[i]];
        assert(packed.len + frame->len <= sizeof packed.bytes);
        memcpy(packed.bytes + packed.len, frame->bytes, frame->len);
        packed.len += frame->len;
    }
    uint64_t seq = 0;
    return sf_sync_rx_apply(&sync_rx, &dest, &dest_index, packed.bytes,
                            packed.len, &seq);
}

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-sync-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);
}

static void append_path(SfWal *wal, unsigned op, const char *path,
                        const void *value, size_t len, uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t path_len = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, path_len);
    uint64_t seq = 0;
    assert(sf_wal_append(wal, op, key, path_len + 1, value, len, &seq));
    assert(seq == expected);
}

static void append_tag(SfWal *wal, const char *path, const char *tag,
                       uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t path_len = strlen(path), tag_len = strlen(tag);
    key[0] = 't';
    memcpy(key + 1, path, path_len);
    key[1 + path_len] = 0;
    memcpy(key + 2 + path_len, tag, tag_len);
    uint64_t seq = 0;
    assert(sf_wal_append(wal, SF_WAL_PUT, key, path_len + tag_len + 2,
                         NULL, 0, &seq));
    assert(seq == expected);
}

static void append_edge(SfWal *wal, const char *from, const char *to,
                        uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t from_len = strlen(from), to_len = strlen(to);
    key[0] = 'e';
    memcpy(key + 1, from, from_len);
    key[1 + from_len] = 0;
    memcpy(key + 2 + from_len, to, to_len);
    uint64_t seq = 0;
    assert(sf_wal_append(wal, SF_WAL_PUT, key, from_len + to_len + 2,
                         NULL, 0, &seq));
    assert(seq == expected);
}

typedef struct {
    WbTx tx;
    WbRx rx;
    unsigned sent;
} WireEndpoint;

static bool emit_wire(void *ctx, const uint8_t *payload, size_t len)
{
    WireEndpoint *wire = ctx;
    WbPacket data, parity;
    assert(len <= WB_BODY);
    assert(wb_send(&wire->tx, 0, payload, len, &data, &parity));
    assert(wb_receive(&wire->rx, 0, data.bytes, data.len));
    if (parity.len)
        assert(wb_receive(&wire->rx, 0, parity.bytes, parity.len));
    wire->sent++;
    return true;
}

// Feed one WAL record (by seq) from one node into another's receiver.
static enum SfSyncResult deliver(SfWal *from, uint64_t seq, SfSyncRx *rx,
                                 SfWal *to, SfIndex *index)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(from, seq, record, sizeof record, &len));
    Inbox *box = &second_inbox;
    box->count = 0;
    assert(sf_sync_send_record(seq, record, len, collect, box));
    enum SfSyncResult result = SF_SYNC_INVALID;
    for (unsigned i = 0; i < box->count; i++)
        result = sf_sync_rx_apply(rx, to, index, box->items[i].bytes,
                                  box->items[i].len, NULL);
    return result;
}

typedef struct {
    char path[64];
    SfWal wal;
    SfIndex index;
} Node;

static Node nodes[5];

// A node with a fixed origin id (tests need determinism; real ones are random).
static Node *make_node(unsigned i, uint32_t origin)
{
    Node *n = &nodes[i];
    fresh_file(n->path);
    assert(sf_wal_open(&n->wal, n->path, true, true));
    SfStamp ident = {origin, 0, 0};
    assert(sf_wal_append_stamped(&n->wal, &ident, SF_WAL_IDENT, NULL, 0, NULL,
                                 0, NULL));
    assert(sf_index_load(&n->index, &n->wal) && n->index.self == origin);
    n->index.gc_candidate = 0; // replicated: no GC until horizons say so
    return n;
}

static void drop_node(Node *n)
{
    assert(sf_wal_close(&n->wal) && unlink(n->path) == 0);
}

// Merge every record of from's WAL into to, as one link replaying a log.
static void sync_all(Node *from, Node *to)
{
    SfSyncRx rx;
    sf_sync_rx_init(&rx);
    for (uint64_t seq = 1; seq < from->wal.next_seq; seq++) {
        enum SfSyncResult r = deliver(&from->wal, seq, &rx, &to->wal, &to->index);
        assert(r == SF_SYNC_OK || r == SF_SYNC_DUPLICATE);
    }
}

static void put(Node *n, const char *path, const char *text)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    assert(sf_index_commit(&n->index, &n->wal, SF_WAL_PUT, key, plen + 1,
                           (const uint8_t *)text, strlen(text), NULL));
}

static void del(Node *n, const char *path)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    assert(sf_index_commit(&n->index, &n->wal, SF_WAL_DELETE, key, plen + 1,
                           NULL, 0, NULL));
}

static bool has(Node *n, const char *path, const char *text)
{
    const uint8_t *value = NULL;
    size_t len = 0;
    if (!sf_index_lookup(&n->index, path, &value, &len))
        return !text;
    return text && len == strlen(text) && !memcmp(value, text, len);
}

static unsigned last_op(Node *n)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    unsigned op = 0;
    assert(sf_wal_read(&n->wal, n->wal.next_seq - 1, record, sizeof record,
                       &len) &&
           sf_wal_parse_record(record, len, &op, NULL, NULL, NULL, NULL, NULL));
    return op;
}

// Concurrent writes converge by last-writer-wins on (lamport, origin) with no
// rebase; losers stay as NOOP dots; records relay through any node.
static void test_multi_node_merge(void)
{
    Node *a = make_node(0, 101), *b = make_node(1, 102), *c = make_node(2, 103);
    put(a, "/x", "a1"); // both stamped lamport 1: origin 102 wins the tie
    put(b, "/x", "b1");
    put(a, "/only-a", "A");
    sync_all(b, a);
    assert(has(a, "/x", "b1"));
    sync_all(a, b);
    assert(has(b, "/x", "b1") && has(b, "/only-a", "A"));
    assert(sf_index_vv(&b->index, 101) == 2 && sf_index_vv(&a->index, 102) == 1);

    // b deletes x; a learns it; c learns everything relayed through a only.
    del(b, "/x");
    sync_all(b, a);
    assert(has(a, "/x", NULL));
    sync_all(a, c);
    assert(has(c, "/x", NULL) && has(c, "/only-a", "A"));
    uint64_t c_tip = c->wal.next_seq;
    sync_all(b, c); // everything already arrived via a: all duplicates
    assert(c->wal.next_seq == c_tip);

    // A late writer that never saw the delete loses to the tombstone.
    Node *d = make_node(3, 104);
    put(d, "/x", "zombie"); // lamport 1 < tombstone's
    sync_all(d, a);
    assert(has(a, "/x", NULL) && last_op(a) == SF_WAL_NOOP);
    assert(sf_index_vv(&a->index, 104) == 1);

    // Replay rebuilds the same state from the WAL alone.
    uint64_t lamport = a->index.lamport;
    assert(sf_wal_close(&a->wal) && sf_wal_open(&a->wal, a->path, false, true));
    assert(sf_index_load(&a->index, &a->wal));
    assert(has(a, "/x", NULL) && has(a, "/only-a", "A") &&
           a->index.self == 101 && a->index.lamport == lamport &&
           sf_index_vv(&a->index, 104) == 1);

    // Fail closed: our own dots coming back (restore from backup), a gap in
    // an origin's stream, an unknown writer below a dropped tombstone.
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    put(a, "/skipped", "s"); // b never gets this dot, so the next is a gap
    put(a, "/mine", "m");
    assert(sf_wal_read(&a->wal, a->wal.next_seq - 1, record, sizeof record,
                       &len));
    Node *e = make_node(4, 101); // a restored copy of a: same origin id
    assert(sf_index_commit_remote(&b->index, &b->wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED); // b lacks a's earlier dots: gap
    put(d, "/y", "y");
    assert(sf_wal_read(&d->wal, d->wal.next_seq - 1, record, sizeof record,
                       &len));
    e->index.gc_watermark = 1000; // d (unknown to e) stamped below it
    assert(sf_index_commit_remote(&e->index, &e->wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(sf_wal_read(&a->wal, 2, record, sizeof record, &len));
    assert(sf_index_commit_remote(&e->index, &e->wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED); // its own origin coming back
    for (unsigned i = 0; i < 5; i++)
        drop_node(&nodes[i]);
}

static enum SfIndexRemote offer(Node *from, uint64_t seq, Node *to)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&from->wal, seq, record, sizeof record, &len));
    return sf_index_commit_remote(&to->index, &to->wal, record, len);
}

// A writer gone for good is retired: its stream is cut at what the issuer
// holds, records past the cut are refused everywhere, records before it still
// arrive, and the cut replicates and replays like any record.
static void test_retire(void)
{
    Node *a = make_node(0, 201), *b = make_node(1, 202), *c = make_node(2, 203);
    put(b, "/b1", "1");
    put(b, "/b2", "2");
    offer(b, 1, a); // IDENT: per-node bookkeeping
    assert(offer(b, 2, a) == SF_INDEX_REMOTE_APPLIED); // a holds b's first write
    // Refused: unknown origin, our own origin, origin 0.
    assert(!sf_index_retire(&a->index, &a->wal, 999, NULL));
    assert(!sf_index_retire(&a->index, &a->wal, 201, NULL));
    assert(!sf_index_retire(&a->index, &a->wal, 0, NULL));
    assert(sf_index_retire(&a->index, &a->wal, 202, NULL));
    uint64_t last = 0;
    assert(sf_index_retired(&a->index, 202, &last) && last == 1);
    assert(last_op(a) == SF_WAL_RETIRE);

    // A concurrent retirement by d, which holds both of b's writes, raises the
    // cut everywhere (max), so b's second write is never stranded.
    Node *d = make_node(3, 204);
    sync_all(b, d);
    assert(sf_index_retire(&d->index, &d->wal, 202, NULL));
    sync_all(a, d);
    assert(sf_index_retired(&d->index, 202, &last) && last == 2);
    sync_all(a, c); // c: cut 1 first, then d's log raises it
    sync_all(d, c);
    assert(sf_index_retired(&c->index, 202, &last) && last == 2);
    assert(has(c, "/b1", "1") && has(c, "/b2", "2"));
    sync_all(d, a);
    assert(sf_index_retired(&a->index, 202, &last) && last == 2);
    assert(has(a, "/b2", "2") && sf_index_vv(&a->index, 202) == 2);

    // The retired node refuses local writes once it learns of it.
    sync_all(a, b);
    assert(sf_index_retired(&b->index, 202, NULL));
    assert(!sf_index_write(&b->index, &b->wal, "/late", 0, "x", 1, NULL));
    assert(!sf_index_retire(&b->index, &b->wal, 201, NULL));

    // Past the cut, a record stamped below a dropped tombstone is refused
    // (could resurrect a key); a newer one is safe and applies.
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    c->index.gc_watermark = 50; // b's third write (oseq 3): low, then high stamp
    SfStamp low = {202, 3, 7}, high = {202, 3, 90};
    uint8_t value = 'z';
    SfWal tmp;
    char tmp_path[64];
    fresh_file(tmp_path);
    assert(sf_wal_open(&tmp, tmp_path, true, true));
    assert(sf_wal_append_stamped(&tmp, &low, SF_WAL_PUT, "p/r", 3, &value, 1,
                                 NULL));
    assert(sf_wal_append_stamped(&tmp, &high, SF_WAL_PUT, "p/r", 3, &value, 1,
                                 NULL));
    assert(sf_wal_read(&tmp, 1, record, sizeof record, &len));
    assert(sf_index_commit_remote(&c->index, &c->wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(sf_wal_read(&tmp, 2, record, sizeof record, &len));
    assert(sf_index_commit_remote(&c->index, &c->wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(has(c, "/r", "z"));
    assert(sf_wal_close(&tmp) && unlink(tmp_path) == 0);

    // Replay rebuilds the same membership.
    assert(sf_wal_close(&c->wal) && sf_wal_open(&c->wal, c->path, false, true));
    assert(sf_index_load(&c->index, &c->wal));
    assert(sf_index_retired(&c->index, 202, &last) && last == 2 &&
           !sf_index_retired(&c->index, 201, NULL) && has(c, "/r", "z"));
    for (unsigned i = 0; i < 4; i++)
        drop_node(&nodes[i]);
}

static Fragment edited(const Fragment *frame, size_t at, uint8_t byte)
{
    Fragment copy = *frame;
    copy.bytes[at] = byte;
    return copy;
}

// Header fields, argument checks and fragment order of the sync wire format.
static void test_frame_checks(void)
{
    // Resend carries seq big-endian: check every byte, a round trip alone
    // would hide a byte-order slip made the same way on both sides.
    uint8_t control[SF_SYNC_RESEND_LEN];
    const uint8_t want[SF_SYNC_RESEND_LEN] = {'S', 'R', 1, 1, 2, 3, 4, 5, 6, 7, 8};
    size_t control_len = 0;
    uint64_t requested = 0;
    assert(sf_sync_encode_resend(UINT64_C(0x0102030405060708), control,
                                 sizeof control, &control_len) &&
           !memcmp(control, want, sizeof want));
    assert(sf_sync_decode_resend(want, sizeof want, &requested) &&
           requested == UINT64_C(0x0102030405060708));
    assert(!sf_sync_encode_resend(7, NULL, sizeof control, &control_len));
    assert(!sf_sync_encode_resend(7, control, sizeof control, NULL));
    uint8_t frag_control[SF_SYNC_FRAG_RESEND_LEN];
    const uint8_t want_frag[SF_SYNC_FRAG_RESEND_LEN] = {
        'S', 'F', 1, 1, 2, 3, 4, 5, 6, 7, 8, 0x12, 0x34};
    uint16_t wanted_frag = 0;
    assert(sf_sync_encode_frag_resend(UINT64_C(0x0102030405060708), 0x1234,
                                      frag_control, sizeof frag_control,
                                      &control_len) &&
           control_len == sizeof want_frag &&
           !memcmp(frag_control, want_frag, sizeof want_frag));
    assert(sf_sync_decode_frag_resend(want_frag, sizeof want_frag, &requested,
                                      &wanted_frag) &&
           requested == UINT64_C(0x0102030405060708) &&
           wanted_frag == 0x1234);
    assert(!sf_sync_encode_frag_resend(0, 1, frag_control,
                                       sizeof frag_control, &control_len));
    assert(!sf_sync_encode_frag_resend(7, 1, frag_control,
                                       sizeof frag_control - 1, &control_len));
    assert(!sf_sync_decode_frag_resend(want_frag, sizeof want_frag - 1,
                                       &requested, &wanted_frag));

    Node *a = make_node(0, 301), *b = make_node(1, 302);
    // Nothing to send still reports how far the peer is covered.
    uint64_t through = 99;
    assert(sf_sync_send_wal(&a->wal, a->wal.next_seq, collect, &second_inbox,
                            &through) &&
           through == a->wal.next_seq - 1);
    static uint8_t big[2500];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 29u + 3u);
    assert(sf_index_write(&a->index, &a->wal, "/f/big", 0, big, sizeof big,
                          NULL)); // seq 2, three fragments
    const char *paths[] = {"/f/1", "/f/2", "/f/3", "/f/4", "/f/5"};
    for (unsigned i = 0; i < 5; i++)
        put(a, paths[i], "v"); // seq 3..7
    SfSyncRx rx;
    sf_sync_rx_init(&rx);
    enum SfSyncResult r = deliver(&a->wal, 1, &rx, &b->wal, &b->index);
    assert(r == SF_SYNC_OK || r == SF_SYNC_DUPLICATE);
    static Inbox split, small;
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&a->wal, 2, record, sizeof record, &len) &&
           sf_sync_send_record(2, record, len, collect, &split) &&
           split.count == 3);
    for (uint64_t seq = 3; seq <= 7; seq++)
        assert(sf_wal_read(&a->wal, seq, record, sizeof record, &len) &&
               sf_sync_send_record(seq, record, len, collect, &small));
    const Fragment *s = split.items, *one = &small.items[0];
    uint64_t seq = 0;
#define APPLY(frame) \
    sf_sync_rx_apply(&rx, &b->wal, &b->index, (frame).bytes, (frame).len, &seq)
    // Each missing store alone is refused before it touches the reassembly.
    assert(sf_sync_rx_apply(&rx, NULL, &b->index, s[0].bytes, s[0].len,
                            &seq) == SF_SYNC_INVALID);
    assert(sf_sync_rx_apply(&rx, &b->wal, NULL, s[0].bytes, s[0].len,
                            &seq) == SF_SYNC_INVALID);
    assert(APPLY(s[0]) == SF_SYNC_INCOMPLETE);
    assert(APPLY(s[2]) == SF_SYNC_FRAG_GAP); // fragment 1 skipped
    assert(rx.active && rx.seq == 2 && rx.next_frag == 1);
    assert(!rx.unparseable); // a bad fragment is not an unparseable record
    assert(APPLY(edited(&s[1], 19, 4)) == SF_SYNC_INVALID); // count changed
    assert(!rx.unparseable);
    // Malformed single frames between fragments must not reset the record
    // being reassembled: each is refused at the header.
    Fragment bad = *one;
    memset(bad.bytes + 4, 0, 8); // seq 0
    assert(APPLY(bad) == SF_SYNC_INVALID);
    bad = edited(one, 15, 10); // total 10: shorter than a WAL header
    memset(bad.bytes + 12, 0, 3);
    bad.len = SF_SYNC_HEADER + 10;
    assert(APPLY(bad) == SF_SYNC_INVALID);
    assert(APPLY(edited(one, 16, 0x80)) == SF_SYNC_INVALID); // index 0x8000
    assert(APPLY(edited(one, 18, 0x80)) == SF_SYNC_INVALID); // count 0x8001
    assert(APPLY(edited(one, 1, 'R')) == SF_SYNC_INVALID);
    assert(APPLY(edited(one, 2, 2)) == SF_SYNC_INVALID); // version
    assert(!rx.unparseable);
    assert(APPLY(s[1]) == SF_SYNC_INCOMPLETE);
    // A later record arriving first waits for the older one to finish.
    assert(APPLY(small.items[0]) == SF_SYNC_FRAG_GAP);
    assert(rx.active && rx.seq == 2 && rx.next_frag == 2);
    assert(!has(b, "/f/1", "v"));
    assert(APPLY(s[2]) == SF_SYNC_OK && seq == 2);
    assert(APPLY(small.items[0]) == SF_SYNC_OK && seq == 3);
    // A lost first fragment starts a record at fragment 0.
    SfSyncRx missing;
    sf_sync_rx_init(&missing);
    missing.agreed = 1;
    assert(sf_sync_rx_apply(&missing, &b->wal, &b->index, s[1].bytes,
                            s[1].len, &seq) == SF_SYNC_FRAG_GAP);
    assert(missing.active && missing.seq == 2 && missing.next_frag == 0);
    assert(sf_sync_rx_apply(&missing, &b->wal, &b->index, s[0].bytes,
                            s[0].len, &seq) == SF_SYNC_INCOMPLETE);
    assert(missing.next_frag == 1);
    // Fragments of a future record are a gap, not reassembly state to keep:
    // otherwise the next in-order record is refused for good.
    SfSyncRx future;
    sf_sync_rx_init(&future);
    future.agreed = 1;
    uint64_t future_seq = 0;
    Fragment ahead = edited(&s[0], 11, 3); // seq 3, two past agreed
    assert(sf_sync_rx_apply(&future, &b->wal, &b->index, ahead.bytes,
                            ahead.len, &future_seq) == SF_SYNC_GAP);
    assert(!future.active);
    ahead = edited(&s[1], 11, 3);
    assert(sf_sync_rx_apply(&future, &b->wal, &b->index, ahead.bytes,
                            ahead.len, &future_seq) == SF_SYNC_INVALID);
    assert(!future.active);
    assert(sf_sync_rx_apply(&future, &b->wal, &b->index, s[0].bytes,
                            s[0].len, &future_seq) == SF_SYNC_INCOMPLETE);
    assert(future.active && future.seq == 2 && future.next_frag == 1);
    // Three whole records in one payload: frame offsets past the first two.
    Fragment three = {.len = 0};
    for (unsigned i = 1; i <= 3; i++) {
        memcpy(three.bytes + three.len, small.items[i].bytes,
               small.items[i].len);
        three.len += small.items[i].len;
    }
    assert(APPLY(three) == SF_SYNC_OK && seq == 6 && rx.agreed == 6);
    assert(has(b, "/f/4", "v") && !has(b, "/f/5", "v"));
#undef APPLY

    // A complete record with an unknown version is what unparseable means.
    SfSyncRx badrx;
    sf_sync_rx_init(&badrx);
    Fragment wrong = *one;
    wrong.bytes[SF_SYNC_HEADER + 4] = 9;
    seq = 0;
    assert(sf_sync_rx_apply(&badrx, &b->wal, &b->index, wrong.bytes,
                            wrong.len, &seq) == SF_SYNC_INVALID);
    assert(badrx.unparseable && badrx.unparseable_version == 9 && !seq);

    // A record of exactly SF_WAL_RECORD_MAX bytes is accepted, and one of
    // exactly SF_SYNC_CHUNK bytes is a single fragment.
    char tmp_path[64];
    SfWal tmp;
    fresh_file(tmp_path);
    assert(sf_wal_open(&tmp, tmp_path, true, true));
    static uint8_t key[SF_WAL_KEY_MAX], value[SF_WAL_VALUE_MAX];
    memset(key, 'k', sizeof key);
    key[0] = 'p';
    SfStamp stamp = {9, 1, 1};
    assert(sf_wal_append_stamped(&tmp, &stamp, SF_WAL_PUT, key, sizeof key,
                                 value, sizeof value, NULL));
    assert(sf_wal_read(&tmp, 1, record, sizeof record, &len) &&
           len == SF_WAL_RECORD_MAX);
    Fragment frame;
    assert(sf_sync_pack_fragment(1, record, len, 0, frame.bytes,
                                 sizeof frame.bytes, &frame.len));
    SfSyncRx fresh;
    sf_sync_rx_init(&fresh);
    assert(sf_sync_rx_apply(&fresh, &b->wal, &b->index, frame.bytes, frame.len,
                            &seq) == SF_SYNC_INCOMPLETE);
    stamp.oseq = stamp.lamport = 2;
    assert(sf_wal_append_stamped(&tmp, &stamp, SF_WAL_PUT, "p/k", 3, value,
                                 SF_SYNC_CHUNK - SF_WAL_HEADER_V2 - 3, NULL));
    assert(sf_wal_read(&tmp, 2, record, sizeof record, &len) &&
           len == SF_SYNC_CHUNK);
    assert(sf_sync_pack_fragment(2, record, len, 0, frame.bytes,
                                 sizeof frame.bytes, &frame.len) &&
           frame.bytes[18] == 0 && frame.bytes[19] == 1);
    assert(!sf_sync_pack_fragment(2, record, len, 1, frame.bytes,
                                  sizeof frame.bytes, &frame.len));
    assert(sf_wal_close(&tmp) && unlink(tmp_path) == 0);
    drop_node(a);
    drop_node(b);
}

int main(void)
{
    char source_path[64], dest_path[64];
    fresh_file(source_path);
    fresh_file(dest_path);
    SfWal source;
    assert(sf_wal_open(&source, source_path, true, true));
    assert(sf_wal_open(&dest, dest_path, true, true));
    assert(sf_index_load(&dest_index, &dest));

    uint8_t big[2500], filled[1500];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 37u + 11u);
    for (size_t i = 0; i < sizeof filled; i++)
        filled[i] = (uint8_t)(i * 13u + 5u);
    append_path(&source, SF_WAL_PUT, "/docs/readme", "hello", 5, 1);
    append_path(&source, SF_WAL_PUT, "/docs/big", big, sizeof big, 2);
    append_path(&source, SF_WAL_DELETE, "/docs/readme", NULL, 0, 3);
    append_path(&source, SF_WAL_PUT, "/projects/a", "A", 1, 4);
    append_tag(&source, "/docs/big", "tag1", 5);
    append_edge(&source, "/docs/big", "/projects/a", 6);

    uint64_t through = 0;
    assert(sf_sync_send_wal(&source, 1, collect, &inbox, &through));
    assert(through == 6 && inbox.count == 8);
    sf_sync_rx_init(&sync_rx);
    unsigned ok = 0, incomplete = 0;
    uint64_t seq = 0;
    for (unsigned i = 0; i < inbox.count; i++) {
        enum SfSyncResult result =
            sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                             inbox.items[i].bytes, inbox.items[i].len, &seq);
        if (result == SF_SYNC_OK)
            ok++;
        else {
            assert(result == SF_SYNC_INCOMPLETE);
            incomplete++;
        }
    }
    assert(ok == 6 && incomplete == 2 && seq == 6);
    assert(dest.next_seq == 7 && dest_index.last_seq == 6);
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(sf_index_lookup(&dest_index, "/docs/big", &value, &value_len));
    assert(value_len == sizeof big && !memcmp(value, big, sizeof big));
    assert(sf_index_lookup(&dest_index, "/projects/a", &value, &value_len));
    assert(value_len == 1 && value[0] == 'A');
    assert(!sf_index_lookup(&dest_index, "/docs/readme", &value, &value_len));
    SfIndexRef refs[4];
    size_t count = 0;
    assert(sf_index_tags(&dest_index, "/docs/big", refs, 4, &count) &&
           count == 1 && refs[0].len == 4 &&
           !memcmp(refs[0].bytes, "tag1", 4));
    assert(sf_index_edges(&dest_index, "/docs/big", refs, 4, &count) &&
           count == 1 && refs[0].len == 11 &&
           !memcmp(refs[0].bytes, "/projects/a", 11));

    unsigned duplicates = 0;
    for (unsigned i = 0; i < inbox.count; i++) {
        enum SfSyncResult result =
            sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                             inbox.items[i].bytes, inbox.items[i].len, &seq);
        if (result == SF_SYNC_DUPLICATE)
            duplicates++;
        else
            assert(result == SF_SYNC_INCOMPLETE);
    }
    assert(duplicates == 6 && dest.next_seq == 7 &&
           dest_index.last_seq == 6);

    append_path(&source, SF_WAL_PUT, "/gap/one", "1", 1, 7);
    append_path(&source, SF_WAL_PUT, "/gap/two", "2", 1, 8);
    assert(sf_sync_send_wal(&source, 8, collect, &second_inbox, &through));
    assert(through == 8 && second_inbox.count == 1);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) == SF_SYNC_GAP);
    assert(seq == 8 && dest.next_seq == 7);
    second_inbox.count = 0;
    assert(sf_sync_send_wal(&source, 7, collect, &second_inbox, &through));
    assert(through == 8 && second_inbox.count == 2);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) == SF_SYNC_OK);
    assert(seq == 7);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[1].bytes,
                           second_inbox.items[1].len, &seq) == SF_SYNC_OK);
    assert(seq == 8 && dest.next_seq == 9);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) ==
           SF_SYNC_DUPLICATE);
    assert(dest.next_seq == 9);

    // Same seq from another legacy (v1) WAL: dedup is by dot, not payload.
    char other_path[64];
    fresh_file(other_path);
    SfWal other;
    assert(sf_wal_open(&other, other_path, true, true));
    for (uint64_t i = 1; i <= 7; i++)
        append_path(&other, SF_WAL_PUT, "/other", "o", 1, i);
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t record_len = 0;
    assert(sf_wal_read(&other, 7, record, sizeof record, &record_len));
    second_inbox.count = 0;
    assert(sf_sync_send_record(7, record, record_len, collect, &second_inbox));
    // Already verified seqs are never re-judged; the first unverified one is.
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) ==
           SF_SYNC_DUPLICATE);
    SfSyncRx behind;
    sf_sync_rx_init(&behind);
    behind.agreed = 6;
    assert(sf_sync_rx_apply(&behind, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) ==
           SF_SYNC_DUPLICATE); // same dot (legacy origin 0): already merged
    // Past the verified prefix is a gap, even when seq == next_seq.
    behind.agreed = 5;
    assert(sf_sync_rx_apply(&behind, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) == SF_SYNC_GAP);
    assert(dest.next_seq == 9);
    assert(sf_wal_close(&other));
    assert(unlink(other_path) == 0);

    uint8_t control[SF_SYNC_RESEND_LEN];
    size_t control_len = 0;
    uint64_t requested = 0;
    assert(sf_sync_encode_resend(7, control, sizeof control, &control_len) &&
           control_len == SF_SYNC_RESEND_LEN);
    assert(sf_sync_decode_resend(control, control_len, &requested) &&
           requested == 7);
    control[0] = 'X';
    assert(!sf_sync_decode_resend(control, control_len, &requested));

    append_path(&source, SF_WAL_PUT, "/frag/big", filled, sizeof filled, 9);
    second_inbox.count = 0;
    assert(sf_sync_send_wal(&source, 9, collect, &second_inbox, &through));
    assert(through == 9 && second_inbox.count == 2);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[1].bytes,
                           second_inbox.items[1].len, &seq) ==
           SF_SYNC_FRAG_GAP); // fragment 0 not here yet
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) ==
           SF_SYNC_INCOMPLETE);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[1].bytes,
                           second_inbox.items[1].len, &seq) == SF_SYNC_OK);
    assert(seq == 9 && dest.next_seq == 10);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[0].bytes,
                           second_inbox.items[0].len, &seq) ==
           SF_SYNC_INCOMPLETE);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index,
                           second_inbox.items[1].bytes,
                           second_inbox.items[1].len, &seq) ==
           SF_SYNC_DUPLICATE);
    assert(dest.next_seq == 10);
    Fragment bad = second_inbox.items[0];
    bad.bytes[0] = 'X';
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index, bad.bytes,
                            bad.len, &seq) == SF_SYNC_INVALID);
    assert(dest.next_seq == 10);

    // Packed payloads: whole one-fragment records back to back.
    append_path(&source, SF_WAL_PUT, "/pack/a", "a", 1, 10);
    append_path(&source, SF_WAL_PUT, "/pack/b", "b", 1, 11);
    append_path(&source, SF_WAL_PUT, "/pack/c", "c", 1, 12);
    append_path(&source, SF_WAL_PUT, "/pack/d", "d", 1, 13);
    append_path(&source, SF_WAL_PUT, "/pack/e", "e", 1, 14);
    append_path(&source, SF_WAL_PUT, "/pack/big", filled, sizeof filled, 15);
    second_inbox.count = 0;
    assert(sf_sync_send_wal(&source, 10, collect, &second_inbox, &through));
    assert(through == 15 && second_inbox.count == 7);
    const Fragment *f = second_inbox.items; // f[i]: seq 10 + i; f[5..6]: big
    assert(pack(f, (unsigned[]){0, 2}, 2) == SF_SYNC_GAP); // 10 merges, 12 gaps
    assert(dest.next_seq == 11);
    assert(pack(f, (unsigned[]){1, 2}, 2) == SF_SYNC_OK);
    assert(dest.next_seq == 13);
    assert(pack(f, (unsigned[]){1, 2}, 2) == SF_SYNC_DUPLICATE);
    assert(pack(f, (unsigned[]){2, 3}, 2) == SF_SYNC_OK); // duplicate, then new
    assert(dest.next_seq == 14);
    assert(pack(f, (unsigned[]){3, 4}, 2) == SF_SYNC_OK);
    assert(dest.next_seq == 15);
    packed.len--; // trailing frame truncated: rejected after the duplicate
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index, packed.bytes,
                            packed.len, &seq) == SF_SYNC_INVALID);
    // A fragment of a split record never rides behind a packed record.
    assert(pack(f, (unsigned[]){4, 5}, 2) == SF_SYNC_INVALID);
    assert(dest.next_seq == 15);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index, f[5].bytes,
                            f[5].len, &seq) == SF_SYNC_INCOMPLETE);
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index, f[6].bytes,
                            f[6].len, &seq) == SF_SYNC_OK);
    assert(dest.next_seq == 16);

    // Bad arguments and malformed frames are refused; nothing is merged.
    size_t rec_len = 0;
    uint8_t frame[SF_SYNC_HEADER + SF_SYNC_CHUNK];
    size_t frame_len = 0;
    assert(sf_wal_read(&source, 1, record, sizeof record, &rec_len));
    assert(!sf_sync_pack_fragment(0, record, rec_len, 0, frame, sizeof frame,
                                  &frame_len));
    assert(!sf_sync_pack_fragment(1, record, SF_WAL_HEADER - 1, 0, frame,
                                  sizeof frame, &frame_len));
    assert(!sf_sync_pack_fragment(2, record, rec_len, 0, frame, sizeof frame,
                                  &frame_len)); // seq is not the record's
    assert(!sf_sync_pack_fragment(1, record, rec_len, 1, frame, sizeof frame,
                                  &frame_len)); // past the last fragment
    assert(!sf_sync_pack_fragment(1, record, rec_len, 0, frame, SF_SYNC_HEADER,
                                  &frame_len)); // no room for the chunk
    assert(!sf_sync_send_record(0, record, rec_len, collect, &second_inbox));
    assert(!sf_sync_send_record(1, record, rec_len, refuse, NULL));
    assert(!sf_sync_send_wal(&source, 0, collect, &second_inbox, &through));
    assert(!sf_sync_send_wal(&source, 1, refuse, NULL, &through));
    assert(!sf_sync_encode_resend(7, control, SF_SYNC_RESEND_LEN - 1,
                                  &control_len));
    assert(!sf_sync_encode_resend(0, control, sizeof control, &control_len));
    assert(sf_sync_encode_resend(7, control, sizeof control, &control_len));
    memset(control + 3, 0, 8);
    assert(!sf_sync_decode_resend(control, control_len, &requested));
    assert(sf_sync_rx_apply(NULL, &dest, &dest_index, frame, 1, &seq) ==
           SF_SYNC_INVALID);
    // A frame claiming one fragment more than total_len needs carries bytes
    // where the record has none.
    assert(sf_sync_pack_fragment(1, record, rec_len, 0, frame, sizeof frame,
                                 &frame_len));
    frame[17] = 1; // frag_index 1
    frame[19] = 2; // frag_count 2
    assert(sf_sync_rx_apply(&sync_rx, &dest, &dest_index, frame, frame_len,
                            &seq) == SF_SYNC_INVALID);
    assert(dest.next_seq == 16);
    assert(!sf_sync_encode_frag_resend(7, 1, control,
                                       SF_SYNC_FRAG_RESEND_LEN - 1,
                                       &control_len));

    assert(sf_wal_close(&source));
    assert(sf_wal_close(&dest));
    assert(unlink(source_path) == 0);
    assert(unlink(dest_path) == 0);

    fresh_file(source_path);
    fresh_file(dest_path);
    assert(sf_wal_open(&source, source_path, true, true));
    assert(sf_wal_open(&dest, dest_path, true, true));
    assert(sf_index_load(&dest_index, &dest));
    append_path(&source, SF_WAL_PUT, "/x", "one", 3, 1);
    append_path(&source, SF_WAL_PUT, "/big", filled, sizeof filled, 2);
    append_path(&source, SF_WAL_DELETE, "/x", NULL, 0, 3);

    WbConfig cfg = {42, 2500, 150000, 0, false, true};
    static WireEndpoint wire;
    assert(wb_init(&wire.tx, &wire.rx, cfg));
    assert(sf_sync_send_wal(&source, 1, emit_wire, &wire, &through));
    assert(through == 3 && wire.sent == 4);
    sf_sync_rx_init(&sync_rx);
    uint64_t now = 0;
    unsigned played = 0, applied = 0;
    while (played < wire.sent) {
        now += 500;
        assert(now < 1000000);
        WbData out;
        enum WbResult result = wb_play(&wire.rx, now, &out);
        if (result == WB_WAIT)
            continue;
        assert(result == WB_PLAY && out.len > 0);
        played++;
        enum SfSyncResult sync =
            sf_sync_rx_apply(&sync_rx, &dest, &dest_index, out.bytes,
                             out.len, &seq);
        assert(sync == SF_SYNC_INCOMPLETE || sync == SF_SYNC_OK);
        if (sync == SF_SYNC_OK)
            applied++;
    }
    assert(played == 4 && applied == 3 && dest.next_seq == 4);
    assert(sf_index_lookup(&dest_index, "/big", &value, &value_len));
    assert(value_len == sizeof filled && !memcmp(value, filled, sizeof filled));
    assert(!sf_index_lookup(&dest_index, "/x", &value, &value_len));
    assert(sf_wal_close(&source));
    assert(sf_wal_close(&dest));
    assert(unlink(source_path) == 0);
    assert(unlink(dest_path) == 0);
    test_multi_node_merge();
    test_retire();
    test_frame_checks();
    puts("sync tests passed");
    return 0;
}
