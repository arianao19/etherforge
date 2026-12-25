// The sync stream, white-box: two nodes in one process over loopback TCP, and
// a hand-made peer that speaks the protocol wrongly.
#undef NDEBUG // checks have side effects: never compile them out
#include "sync.c"

#include "monotime.h"
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-sync-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(path) == 0);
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

static enum SfIndexRemote offer(Node *from, uint64_t seq, Node *to)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&from->wal, seq, record, sizeof record, &len));
    return sf_index_commit_remote(&to->index, &to->wal, record, len);
}

// Merge every record of from's WAL into to, as one link replaying a log.
static void sync_all(Node *from, Node *to)
{
    for (uint64_t seq = 1; seq < from->wal.next_seq; seq++)
        assert(offer(from, seq, to) != SF_INDEX_REMOTE_REJECTED);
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

static char key_path[64];
static SfSync sync_a, sync_b;

static uint64_t now_us(void)
{
    return sf_monotonic_ns() / 1000u;
}

static struct sockaddr_in loopback(uint16_t port)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(UINT32_C(0x7f000001));
    address.sin_port = htons(port);
    return address;
}

static uint16_t free_port(void)
{
    struct sockaddr_in address = loopback(0);
    socklen_t len = sizeof address;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && bind(fd, (struct sockaddr *)&address, len) == 0 &&
           getsockname(fd, (struct sockaddr *)&address, &len) == 0);
    close(fd);
    return ntohs(address.sin_port);
}

static void open_sync(SfSync *sync, Node *n, uint32_t session, uint16_t port,
                      uint32_t peer, uint16_t peer_port)
{
    struct sockaddr_in address = loopback(peer_port);
    SfSyncPeer peers[1];
    memset(peers, 0, sizeof peers);
    memcpy(&peers[0].addr, &address, sizeof address);
    peers[0].addr_len = sizeof address;
    peers[0].session = peer;
    SfSyncOptions options = {session, port, key_path, peers, 1};
    assert(sf_sync_open(sync, &options, &n->wal, &n->index));
}

static void pass(void)
{
    struct pollfd fds[2 * SF_SYNC_FDS];
    uint64_t now = now_us();
    sf_sync_service(&sync_a, now);
    sf_sync_service(&sync_b, now);
    nfds_t count = sf_sync_poll(&sync_a, fds);
    count += sf_sync_poll(&sync_b, fds + count);
    (void)poll(fds, count, 1);
}

static bool same_vector(const SfIndex *x, const SfIndex *y)
{
    for (uint32_t i = 0; i < x->origin_count; i++)
        if (x->vv[i] != sf_index_vv(y, x->origins[i]))
            return false;
    return true;
}

static bool status_is(const char *want, bool ok)
{
    char text[128];
    return sf_sync_status(&sync_a, text, sizeof text) == ok &&
           !strcmp(text, want);
}

static void settle(Node *a, Node *b)
{
    uint64_t end = now_us() + 10000000;
    while (!same_vector(&a->index, &b->index) ||
           !same_vector(&b->index, &a->index) ||
           sync_a.links[0].beat_mark != beat_mark(&sync_a) ||
           sync_b.links[0].beat_mark != beat_mark(&sync_b) ||
           sync_a.links[0].base_seq != a->wal.next_seq ||
           sync_b.links[0].base_seq != b->wal.next_seq) {
        assert(now_us() < end);
        pass();
    }
}

// What a restart, a lost connection and a relayed write cost: never a record
// the peer already has.
static void test_stream(void)
{
    Node *a = make_node(0, 301), *b = make_node(1, 302);
    static char big[60000];
    memset(big, 'z', sizeof big - 1);
    for (unsigned i = 0; i < 3000; i++)
        put(a, "/many", "0123456789");
    put(a, "/big", big);
    put(b, "/b", "B");
    uint16_t port_a = free_port(), port_b = free_port();
    open_sync(&sync_a, a, 1, port_a, 2, port_b);
    open_sync(&sync_b, b, 2, port_b, 1, port_a);
    settle(a, b);
    assert(has(b, "/big", big) && has(a, "/b", "B"));
    // Neither node echoes what the other sent it.
    assert(sync_a.records_sent == 3001 && sync_b.records_sent == 1);
    assert(sync_a.links[0].caught_up && sync_a.links[0].heard);
    // Nothing in flight, so everything either wrote may be collected.
    assert(a->index.gc_candidate && b->index.gc_candidate);

    // The status compares what each side holds, not positions in the log: a
    // record the peer passed over because it rejected it is still missing.
    assert(status_is("peer 2: in sync\n", true));
    SfLink *link = &sync_a.links[0];
    SfVector peer_has = link->has;
    vector_raise(&link->has, b->index.self, 3);
    assert(status_is("peer 2: writes to send: 0, to receive: 2\n", false));
    link->has = peer_has;
    char tiny[8];
    assert(!sf_sync_status(&sync_a, tiny, sizeof tiny) &&
           strlen(tiny) < sizeof tiny);

    // Live writes, both ways, one record each.
    put(a, "/live", "1");
    uint64_t acknowledged = link->base_seq;
    link->base_seq = a->wal.next_seq;
    assert(status_is("peer 2: writes to send: 1, to receive: 0\n", false));
    link->base_seq = acknowledged;
    put(b, "/live2", "2");
    settle(a, b);
    assert(has(b, "/live", "1") && has(a, "/live2", "2") &&
           sync_a.records_sent == 3002 && sync_b.records_sent == 2);

    // Idle: only the 5 s heartbeat is left, and poll may sleep.
    uint64_t beat = sync_a.links[0].beat_at;
    for (unsigned i = 0; i < 200 && now_us() - beat < BEAT_US / 2; i++)
        pass(); // on a slow machine 200 passes outlast the heartbeat
    assert(sync_a.links[0].beat_at == beat && sf_sync_timeout(&sync_a) == 250);

    // The connection breaks: go on where the peer acknowledged.
    uint64_t base = sync_a.links[0].base_seq;
    out_close(&sync_a.links[0], now_us());
    put(a, "/after", "cut");
    settle(a, b);
    assert(has(b, "/after", "cut") && sync_a.records_sent == 3003);
    assert(base > 3000 && sync_a.links[0].base_seq == base + 1);

    // A peer that went silent is given up, both ways, and found again.
    for (unsigned i = 0; i < 100; i++)
        pass(); // an answer still on its way would be a sign of life
    sync_a.links[0].out.since -= SILENCE_US + 1;
    sync_a.links[0].in.since -= SILENCE_US + 1;
    int out = sync_a.links[0].out.fd, in = sync_a.links[0].in.fd;
    assert(out >= 0 && in >= 0);
    sf_sync_service(&sync_a, now_us());
    assert(sync_a.links[0].out.fd < 0 && sync_a.links[0].in.fd < 0);
    settle(a, b);

    // A restarts: the vectors say B lacks only the new write.
    sf_sync_close(&sync_a);
    put(a, "/again", "x");
    open_sync(&sync_a, a, 1, port_a, 2, port_b);
    assert(!a->index.frozen);
    settle(a, b);
    assert(has(b, "/again", "x") && sync_a.records_sent == 1);

    // B restarts with everything: nothing is sent or read again.
    sf_sync_close(&sync_b);
    open_sync(&sync_b, b, 2, port_b, 1, port_a);
    settle(a, b);
    assert(sync_a.records_sent == 1 && sync_b.records_sent == 0);

    // Nothing a peer can see is ahead of the disk.
    put(a, "/disk", "d");
    assert(a->wal.synced_end < a->wal.valid_end);
    uint64_t end = now_us() + 5000000;
    while (!has(b, "/disk", "d")) {
        assert(now_us() < end);
        pass();
    }
    assert(a->wal.synced_end == a->wal.valid_end);

    // After a failed flush the node says nothing at all.
    uint64_t tip = a->wal.next_seq;
    a->wal.next_seq = UINT64_MAX;
    sf_sync_service(&sync_a, now_us());
    assert(sync_a.links[0].out.fd < 0 && sync_a.links[0].in.fd < 0 &&
           sync_a.listen_fd < 0);
    a->wal.next_seq = tip;
    sf_sync_close(&sync_a);
    sf_sync_close(&sync_b);
    drop_node(a);
    drop_node(b);
}

// ---- a hand-made peer: session 9, talking to sync_a (session 1) ----

typedef struct {
    int fd;
    SfAuth auth;
    uint8_t hello[SF_SYNC_HELLO];
} Fake;

static Fake fake_dial(uint16_t port, uint32_t from, uint32_t to, uint32_t format)
{
    Fake f;
    memset(&f, 0, sizeof f);
    struct sockaddr_in address = loopback(port);
    f.fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(f.fd >= 0 &&
           connect(f.fd, (struct sockaddr *)&address, sizeof address) == 0);
    memcpy(f.hello, "SFS\3", 4);
    put_be(f.hello + 4, from, 4);
    put_be(f.hello + 8, to, 4);
    put_be(f.hello + 12, format, 4);
    assert(random_bytes(f.hello + 16, SF_SYNC_NONCE));
    return f;
}

// Reads len bytes while the node runs; false when the node hangs up.
static bool fake_read(const Fake *f, uint8_t *out, size_t len)
{
    uint64_t end = now_us() + 10000000;
    for (size_t have = 0; have < len;) {
        assert(now_us() < end);
        sf_sync_service(&sync_a, now_us());
        struct pollfd p = {f->fd, POLLIN, 0};
        if (poll(&p, 1, 1) <= 0)
            continue;
        ssize_t got = recv(f->fd, out + have, len - have, 0);
        if (got <= 0)
            return false;
        have += (size_t)got;
    }
    return true;
}

static bool hung_up(const Fake *f)
{
    uint8_t byte;
    bool closed = !fake_read(f, &byte, 1);
    close(f->fd);
    return closed;
}

static void fake_send(const Fake *f, const uint8_t *bytes, size_t len)
{
    assert(send(f->fd, bytes, len, 0) == (ssize_t)len);
}

static void fake_frame(Fake *f, const uint8_t *payload, size_t len)
{
    static uint8_t buf[SF_SYNC_FRAME];
    memcpy(buf + SF_SYNC_HEAD, payload, len);
    size_t size = frame_seal(&f->auth.tx, buf, len);
    assert(size);
    fake_send(f, buf, size);
}

// Hello, nonce and vector; the caller proves the key or does not.
static Fake fake_open(uint16_t port)
{
    Fake f = fake_dial(port, 9, 1, SF_WAL_FORMAT);
    uint8_t script[SF_SYNC_HELLO + SF_SYNC_NONCE], head[SF_SYNC_HEAD];
    uint8_t rest[SF_SYNC_OVERHEAD + SF_SYNC_SMALL];
    memcpy(script, f.hello, SF_SYNC_HELLO);
    fake_send(&f, f.hello, sizeof f.hello);
    assert(fake_read(&f, script + SF_SYNC_HELLO, SF_SYNC_NONCE) &&
           sf_auth_init(&f.auth, sync_a.key, sync_a.key_len, script,
                        sizeof script, true));
    assert(fake_read(&f, head, sizeof head));
    size_t body = (size_t)get_be(head, SF_SYNC_HEAD), len = 0;
    assert(body <= SF_SYNC_SMALL);
    memcpy(rest, head, sizeof head);
    assert(fake_read(&f, rest + SF_SYNC_HEAD, body + SF_AUTH_TAG) &&
           frame_open(&f.auth.rx, rest, body + SF_SYNC_OVERHEAD, SF_SYNC_SMALL,
                      &len) == 1 &&
           rest[SF_SYNC_HEAD] == 'V');
    return f;
}

static Fake fake_stream(uint16_t port)
{
    Fake f = fake_open(port);
    fake_frame(&f, (const uint8_t *)"K", 1);
    return f;
}

static void test_hostile(void)
{
    Node *a = make_node(0, 401), *c = make_node(1, 402);
    put(a, "/a", "A");
    put(c, "/c1", "1");
    put(c, "/c2", "2");
    uint16_t port = free_port();
    open_sync(&sync_a, a, 1, port, 9, free_port());
    SfLink *link = &sync_a.links[0];

    // Not our protocol, not for us, not a peer.
    Fake f = fake_dial(port, 9, 1, SF_WAL_FORMAT);
    f.hello[3] = 2;
    fake_send(&f, f.hello, sizeof f.hello);
    assert(hung_up(&f));
    f = fake_dial(port, 9, 7, SF_WAL_FORMAT);
    fake_send(&f, f.hello, sizeof f.hello);
    assert(hung_up(&f));
    f = fake_dial(port, 8, 1, SF_WAL_FORMAT);
    fake_send(&f, f.hello, sizeof f.hello);
    assert(hung_up(&f) && !link->told_format);
    // Another WAL format: refused before anything is exchanged.
    f = fake_dial(port, 9, 1, SF_WAL_FORMAT + 1);
    fake_send(&f, f.hello, sizeof f.hello);
    assert(hung_up(&f) && link->told_format);

    // A wrong first frame never becomes the link's stream.
    f = fake_open(port);
    f.auth.tx.mac[0] ^= 1;
    fake_frame(&f, (const uint8_t *)"K", 1);
    assert(hung_up(&f) && link->in.fd < 0);
    // Neither does a recorded handshake: the nonce it answers is gone.
    f = fake_open(port);
    uint8_t taped[SF_SYNC_OVERHEAD + 1];
    taped[SF_SYNC_HEAD] = 'K';
    assert(frame_seal(&f.auth.tx, taped, 1) == sizeof taped);
    fake_send(&f, taped, sizeof taped);
    while (link->in.fd < 0)
        sf_sync_service(&sync_a, now_us());
    int first = link->in.fd;
    Fake replay = fake_dial(port, 9, 1, SF_WAL_FORMAT);
    fake_send(&replay, f.hello, sizeof f.hello);
    fake_send(&replay, taped, sizeof taped);
    uint8_t skip[SF_SYNC_NONCE + SF_SYNC_OVERHEAD + SF_SYNC_SMALL];
    while (fake_read(&replay, skip, 1))
        ;
    close(replay.fd);
    assert(link->in.fd == first);
    // The same peer coming back replaces its old stream.
    Fake again = fake_stream(port);
    assert(hung_up(&f) && link->in.fd >= 0);

    // Records in order merge; a repeated one is harmless.
    static uint8_t p[SF_SYNC_PAYLOAD];
    size_t size = 0, len = 1;
    p[0] = 'R';
    for (uint64_t seq = 2; seq < 5; seq++) { // 1 is IDENT
        assert(sf_wal_read(&c->wal, seq == 4 ? 3 : seq, p + len + 4,
                           SF_WAL_RECORD_MAX, &size));
        put_be(p + len, size, 4);
        len += 4 + size;
    }
    fake_frame(&again, p, len);
    while (!has(a, "/c2", "2"))
        sf_sync_service(&sync_a, now_us());
    assert(sf_index_vv(&a->index, 402) == 2 && again.fd >= 0);
    uint64_t tip = a->wal.next_seq;

    // Every malformed frame ends the stream and merges nothing.
    for (unsigned i = 0; i < 9; i++) {
        f = i ? fake_stream(port) : again;
        len = 1;
        memset(p, 0, 64);
        p[0] = 'R';
        if (i == 0) { // damaged on the way
            uint8_t raw[SF_SYNC_OVERHEAD + 1] = {0, 0, 0, 1, 'H'};
            fake_send(&f, raw, sizeof raw);
        } else if (i == 1) { // longer than any frame
            uint8_t raw[SF_SYNC_HEAD];
            put_be(raw, SF_SYNC_PAYLOAD + 1, 4);
            fake_send(&f, raw, sizeof raw);
        } else if (i == 2) { // empty
            uint8_t raw[SF_SYNC_HEAD] = {0};
            fake_send(&f, raw, sizeof raw);
        } else if (i == 3) { // unknown type
            p[0] = 'X';
        } else if (i == 4) { // record longer than its frame
            put_be(p + 1, 100, 4);
            len = 40;
        } else if (i == 5) { // no room for a record length
            len = 3;
        } else if (i == 6) { // not a WAL record
            put_be(p + 1, 48, 4);
            len = 53;
        } else if (i == 7) { // heartbeat shorter than its count
            p[0] = 'H';
            p[10] = 2;
            len = 31;
        } else { // a gap: write 4 of an origin we have 2 of
            put(c, "/c3", "3");
            put(c, "/c4", "4");
            assert(sf_wal_read(&c->wal, c->wal.next_seq - 1, p + 5,
                               SF_WAL_RECORD_MAX, &size));
            put_be(p + 1, size, 4);
            len = 5 + size;
        }
        if (i > 2)
            fake_frame(&f, p, len);
        assert(hung_up(&f) && a->wal.next_seq == tip);
    }
    assert(link->told_bad && link->bad_origin == 402 && link->bad_oseq == 4);

    // Our own write coming back from further on: restored from a backup.
    f = fake_stream(port);
    memset(p, 0, 64);
    p[0] = 'H';
    p[10] = 1;
    put_be(p + 11, 401, 4);
    put_be(p + 15, 50, 8);
    fake_frame(&f, p, 31);
    while (!sync_a.self_behind)
        sf_sync_service(&sync_a, now_us());
    assert(a->index.frozen);
    close(f.fd);

    // Strangers holding every place do not keep a peer out.
    int idle[SF_SYNC_PENDING + 2];
    for (unsigned i = 0; i < SF_SYNC_PENDING + 2; i++) {
        struct sockaddr_in address = loopback(port);
        idle[i] = socket(AF_INET, SOCK_STREAM, 0);
        assert(connect(idle[i], (struct sockaddr *)&address, sizeof address) ==
               0);
        sf_sync_service(&sync_a, now_us());
    }
    f = fake_stream(port);
    close(f.fd);
    for (unsigned i = 0; i < SF_SYNC_PENDING + 2; i++)
        close(idle[i]);
    sf_sync_close(&sync_a);
    drop_node(a);
    drop_node(c);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    os_main_init(&argc, &argv);
#else
    (void)argc, (void)argv;
#endif
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    fresh_file(key_path);
    int fd = open(key_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 &&
           write(fd, "0123456789abcdef0123456789abcdef", 32) == 32 &&
           close(fd) == 0);
    test_multi_node_merge();
    test_retire();
    test_stream();
    test_hostile();
    assert(unlink(key_path) == 0);
    puts("sync tests passed");
    return 0;
}
