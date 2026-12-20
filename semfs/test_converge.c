// Randomized convergence check for N-node replication (property test).
//
// Each seed runs NODES replicas through random local writes/deletes, random
// per-link log delivery (in order per link, with duplicates), restarts
// (index rebuilt from the WAL) and, at quiescent points, tombstone GC. At the
// end every replica must equal an independent oracle: for each key, the
// write with the highest (lamport, origin) stamp ever made. Usage:
//   ./test_converge [seeds] [steps]
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "index.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <unistd.h>
#endif

enum { NODES = 4, KEYS = 24, DIRS = 8 };

typedef struct {
    char path[64];
    SfWal wal;
    SfIndex index;
} Node;

typedef struct {
    bool written, deleted;
    SfStamp stamp;
    char value[32];
} Truth;

static Node nodes[NODES];
static uint64_t cursor[NODES][NODES]; // next seq of j's WAL to deliver to i
static Truth truth[KEYS];
static uint64_t rng;
static unsigned stats_writes, stats_deletes, stats_dirs, stats_merged,
    stats_noops, stats_restarts, stats_gc, stats_compactions;

static uint64_t next_random(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static void key_path(unsigned k, char *out)
{
    snprintf(out, 16, "/k%u", k);
}

static void dir_path(unsigned k, char *out)
{
    snprintf(out, 16, "/d%u", k);
}

typedef struct {
    bool present, live, has_v2_kill, has_generation;
    bool visible, visible_dir, gen_ok;
    uint64_t gen;
    SfStamp v2_kill, generation;
    uint32_t head_count;
    struct {
        SfStamp stamp;
        uint64_t size, mtime;
        uint32_t val_len;
        uint8_t kind;
        bool live;
    } heads[16];
} DirState;

static DirState dir_state(const SfIndex *index, const char *path)
{
    DirState st;
    memset(&st, 0, sizeof st);
    st.visible = sf_index_exists(index, path, &st.visible_dir);
    st.gen_ok = sf_index_generation(index, path, &st.gen);
    size_t plen = strlen(path);
    for (uint32_t i = 0; i < index->entry_count; i++) {
        const SfIndexSlot *s = &index->slots[i];
        if (s->key_len != plen + 1 || index->keys[s->key_off] != 'd' ||
            memcmp(index->keys + s->key_off + 1, path, plen))
            continue;
        st.present = true;
        st.live = s->live;
        st.has_v2_kill = s->has_v2_kill;
        st.has_generation = s->has_generation;
        st.v2_kill.origin = s->v2_kill.origin;
        st.v2_kill.oseq = s->v2_kill.oseq;
        st.v2_kill.lamport = s->v2_kill.lamport;
        st.generation.origin = s->generation.origin;
        st.generation.oseq = s->generation.oseq;
        st.generation.lamport = s->generation.lamport;
        st.head_count = s->head_count;
        assert(st.head_count <= 16);
        for (uint32_t h = 0; h < st.head_count; h++) {
            const SfHead *rh = &s->heads[h];
            st.heads[h].stamp.origin = rh->stamp.origin;
            st.heads[h].stamp.oseq = rh->stamp.oseq;
            st.heads[h].stamp.lamport = rh->stamp.lamport;
            st.heads[h].size = rh->size;
            st.heads[h].mtime = rh->mtime;
            st.heads[h].val_len = rh->val_len;
            st.heads[h].kind = rh->kind;
            st.heads[h].live = rh->live;
        }
        break;
    }
    return st;
}

static void capture_dirs(const SfIndex *index, DirState out[DIRS])
{
    for (unsigned k = 0; k < DIRS; k++) {
        char path[16];
        dir_path(k, path);
        out[k] = dir_state(index, path);
    }
}

static void check_dirs_converged(void)
{
    static DirState first[DIRS], other[DIRS];
    capture_dirs(&nodes[0].index, first);
    for (unsigned i = 1; i < NODES; i++) {
        capture_dirs(&nodes[i].index, other);
        for (unsigned k = 0; k < DIRS; k++)
            assert(!memcmp(&first[k], &other[k], sizeof first[k]));
    }
}

static void last_stamp(Node *n, SfStamp *stamp)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&n->wal, n->wal.next_seq - 1, record, sizeof record,
                       &len));
    sf_wal_record_stamp(record, stamp);
}

static bool newer(const SfStamp *a, const SfStamp *b)
{
    return a->lamport > b->lamport ||
           (a->lamport == b->lamport && a->origin > b->origin);
}

static void observe(unsigned k, bool deleted, const char *value,
                    const SfStamp *stamp)
{
    Truth *t = &truth[k];
    if (t->written && !newer(stamp, &t->stamp))
        return;
    t->written = true;
    t->deleted = deleted;
    t->stamp = *stamp;
    snprintf(t->value, sizeof t->value, "%s", value ? value : "");
}

static uint64_t seed_now;

static void open_node(unsigned i)
{
    Node *n = &nodes[i];
    assert(sf_wal_open(&n->wal, n->path, true, true));
    if (n->wal.next_seq == 1) {
        // Seed-derived origin ids keep runs reproducible (real ids are random).
        SfStamp ident = {(uint32_t)(seed_now * NODES + i + 1), 0, 0};
        assert(sf_wal_append_stamped(&n->wal, &ident, SF_WAL_IDENT, NULL, 0,
                                     NULL, 0, NULL));
    }
    assert(sf_index_load(&n->index, &n->wal));
    n->index.gc_candidate = 0; // replicated: GC only at proven horizons
}

static void local_write(unsigned i, unsigned step)
{
    Node *n = &nodes[i];
    unsigned k = (unsigned)(next_random() % KEYS);
    char path[16], value[32];
    key_path(k, path);
    snprintf(value, sizeof value, "n%us%u", i, step);
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path), klen = plen + 1;
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    if (!sf_index_commit(&n->index, &n->wal, SF_WAL_PUT, key, klen,
                         (const uint8_t *)value, strlen(value), NULL)) {
        assert(!"local write failed"); // KEYS slots always fit
        return;
    }
    SfStamp stamp;
    last_stamp(n, &stamp);
    observe(k, false, value, &stamp);
    stats_writes++;
}

static void local_dir_op(unsigned i)
{
    Node *n = &nodes[i];
    unsigned k = (unsigned)(next_random() % DIRS);
    char path[16];
    dir_path(k, path);
    bool is_dir = false;
    bool exists = sf_index_exists(&n->index, path, &is_dir);
    unsigned op = (unsigned)(next_random() % 3);
    if (op == 0 && !exists) {
        if (sf_index_create(&n->index, &n->wal, path, true, NULL))
            stats_dirs++;
    } else if (op == 1 && exists && is_dir) {
        if (sf_index_remove(&n->index, &n->wal, path, NULL))
            stats_dirs++;
    } else if (op == 2 && exists && is_dir) {
        unsigned k2 = (unsigned)(next_random() % DIRS);
        char to[16];
        dir_path(k2, to);
        if (!strcmp(path, to))
            return;
        bool busy = false;
        if (sf_index_rename(&n->index, &n->wal, path, to, &busy, NULL))
            stats_dirs++;
    }
}

static void local_delete(unsigned i)
{
    Node *n = &nodes[i];
    unsigned k = (unsigned)(next_random() % KEYS);
    char path[16];
    key_path(k, path);
    const uint8_t *value = NULL;
    size_t len = 0;
    if (!sf_index_lookup(&n->index, path, &value, &len))
        return;
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    assert(sf_index_commit(&n->index, &n->wal, SF_WAL_DELETE, key, plen + 1,
                           NULL, 0, NULL));
    SfStamp stamp;
    last_stamp(n, &stamp);
    observe(k, true, NULL, &stamp);
    stats_deletes++;
}

// One record over link j -> i; returns false when the link is drained.
static bool deliver(unsigned i, unsigned j, bool duplicate)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    Node *from = &nodes[j], *to = &nodes[i];
    uint64_t seq = cursor[i][j];
    if (duplicate && seq > 1)
        seq--; // the stream replays an already merged record
    if (seq >= from->wal.next_seq)
        return false;
    size_t len = 0;
    assert(sf_wal_read(&from->wal, seq, record, sizeof record, &len));
    enum SfIndexRemote r = sf_index_commit_remote(&to->index, &to->wal,
                                                  record, len);
    assert(r != SF_INDEX_REMOTE_REJECTED);
    assert(seq == cursor[i][j] || r == SF_INDEX_REMOTE_DUPLICATE);
    if (r == SF_INDEX_REMOTE_APPLIED) {
        stats_merged++;
        static uint8_t mine[SF_WAL_RECORD_MAX];
        size_t mine_len = 0;
        unsigned op = 0;
        assert(sf_wal_read(&to->wal, to->wal.next_seq - 1, mine, sizeof mine,
                           &mine_len) &&
               sf_wal_parse_record(mine, mine_len, &op, NULL, NULL, NULL,
                                   NULL, NULL));
        stats_noops += op == SF_WAL_NOOP;
    }
    if (seq == cursor[i][j])
        cursor[i][j]++;
    return true;
}

static void quiesce(void)
{
    bool moved = true;
    while (moved) {
        moved = false;
        for (unsigned i = 0; i < NODES; i++)
            for (unsigned j = 0; j < NODES; j++)
                while (i != j && deliver(i, j, false))
                    moved = true;
    }
}

// Every write now sits on every node, so no in-flight write can be stamped
// at or below the smallest clock: that is a safe horizon for everyone.
static void collect_tombstones(void)
{
    quiesce();
    uint64_t horizon = UINT64_MAX;
    for (unsigned i = 0; i < NODES; i++)
        if (nodes[i].index.lamport < horizon)
            horizon = nodes[i].index.lamport;
    for (unsigned i = 0; i < NODES; i++)
        nodes[i].index.gc_candidate = horizon;
    stats_gc++;
}

static void snapshot(const Node *n, char out[KEYS][32], bool present[KEYS])
{
    for (unsigned k = 0; k < KEYS; k++) {
        char path[16];
        key_path(k, path);
        const uint8_t *value = NULL;
        size_t len = 0;
        present[k] = sf_index_lookup(&n->index, path, &value, &len);
        memset(out[k], 0, 32);
        if (present[k]) {
            assert(len < 32);
            memcpy(out[k], value, len);
        }
    }
}

static void restart(unsigned i)
{
    static char before[KEYS][32], after[KEYS][32];
    bool had[KEYS], has[KEYS];
    static DirState dirs_before[DIRS], dirs_after[DIRS];
    Node *n = &nodes[i];
    snapshot(n, before, had);
    capture_dirs(&n->index, dirs_before);
    uint64_t lamport = n->index.lamport, candidate = n->index.gc_candidate;
    uint32_t self = n->index.self;
    // Half the restarts compact first: peers then read NOOPs for dropped data.
    if (next_random() % 2) {
        off_t size = lseek(n->wal.fd, 0, SEEK_END);
        uint64_t next = n->wal.next_seq;
        assert(sf_index_compact(&n->index, &n->wal, n->path));
        assert(n->wal.next_seq == next && lseek(n->wal.fd, 0, SEEK_END) <= size);
        stats_compactions++;
    }
    assert(sf_wal_close(&n->wal));
    open_node(i);
    n->index.gc_candidate = candidate;
    snapshot(n, after, has);
    capture_dirs(&n->index, dirs_after);
    // Replay (including logged GC horizons) rebuilds exactly the live state.
    assert(!memcmp(had, has, sizeof had) && !memcmp(before, after, sizeof before));
    for (unsigned k = 0; k < DIRS; k++)
        assert(!memcmp(&dirs_before[k], &dirs_after[k], sizeof dirs_before[k]));
    assert(n->index.lamport == lamport && n->index.self == self);
    stats_restarts++;
}

static void check_converged(void)
{
    static char state[KEYS][32];
    bool present[KEYS];
    for (unsigned i = 0; i < NODES; i++) {
        snapshot(&nodes[i], state, present);
        for (unsigned k = 0; k < KEYS; k++) {
            const Truth *t = &truth[k];
            bool expect = t->written && !t->deleted;
            assert(present[k] == expect);
            if (expect)
                assert(!strcmp(state[k], t->value));
        }
        for (unsigned j = 0; j < NODES; j++) {
            uint32_t origin = nodes[j].index.self;
            assert(sf_index_vv(&nodes[i].index, origin) ==
                   sf_index_vv(&nodes[j].index, origin));
        }
    }
}

// Concurrent edits of different chunks of one multi-MiB file: both versions
// survive as heads, one as a conflict copy, and neither is a byte mix.
static void test_multichunk_conflict(void)
{
    const uint64_t size = UINT64_C(2) * 1024 * 1024;
    uint8_t *base = malloc((size_t)size);
    uint8_t *va = malloc((size_t)size);
    uint8_t *vb = malloc((size_t)size);
    uint8_t *got = malloc((size_t)size);
    assert(base && va && vb && got);
    for (size_t i = 0; i < size; i++)
        base[i] = (uint8_t)(i * 13 + 1);
    memcpy(va, base, (size_t)size);
    memcpy(vb, base, (size_t)size);
    memset(va + 100, 'A', 200);
    uint64_t boff = (UINT64_C(1) << 20) + 77; // chunk 16, far from chunk 0
    memset(vb + boff, 'B', 200);
    for (unsigned i = 0; i < 2; i++) {
        Node *n = &nodes[i];
        snprintf(n->path, sizeof n->path, "/tmp/semfs-conv2-%u-XXXXXX", i);
        int fd = mkstemp(n->path);
        assert(fd >= 0 && close(fd) == 0 && unlink(n->path) == 0);
        assert(sf_wal_open(&n->wal, n->path, true, true));
        SfStamp ident = {(uint32_t)(900 + i), 0, 0};
        assert(sf_wal_append_stamped(&n->wal, &ident, SF_WAL_IDENT, NULL, 0,
                                     NULL, 0, NULL));
        assert(sf_index_load(&n->index, &n->wal));
        n->index.gc_candidate = 0;
    }
    assert(sf_index_write(&nodes[0].index, &nodes[0].wal, "/big", 0, base,
                          (size_t)size, NULL));
    // Sync the base version to node 1.
    static uint8_t rec[SF_WAL_RECORD_MAX];
    for (uint64_t seq = 1; seq < nodes[0].wal.next_seq; seq++) {
        size_t len = 0;
        assert(sf_wal_read(&nodes[0].wal, seq, rec, sizeof rec, &len));
        enum SfIndexRemote r = sf_index_commit_remote(
            &nodes[1].index, &nodes[1].wal, rec, len);
        assert(r == SF_INDEX_REMOTE_APPLIED ||
               r == SF_INDEX_REMOTE_DUPLICATE);
    }
    uint64_t start[2] = {nodes[0].wal.next_seq, nodes[1].wal.next_seq};
    // Two sessions pin the same base and edit different chunks.
    assert(sf_index_stage_write(&nodes[0].index, &nodes[0].wal, "/big", 100,
                                va + 100, 200));
    assert(sf_index_stage_write(&nodes[1].index, &nodes[1].wal, "/big", boff,
                                vb + boff, 200));
    assert(sf_index_session_commit(&nodes[0].index, &nodes[0].wal, "/big"));
    assert(sf_index_session_commit(&nodes[1].index, &nodes[1].wal, "/big"));
    // Exchange logs in both directions, in order.
    for (unsigned from = 0; from < 2; from++) {
        unsigned to = 1 - from;
        for (uint64_t seq = start[from];
             seq < nodes[from].wal.next_seq; seq++) {
            size_t len = 0;
            assert(sf_wal_read(&nodes[from].wal, seq, rec, sizeof rec, &len));
            enum SfIndexRemote r = sf_index_commit_remote(
                &nodes[to].index, &nodes[to].wal, rec, len);
            assert(r == SF_INDEX_REMOTE_APPLIED ||
                   r == SF_INDEX_REMOTE_DUPLICATE);
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        Node *n = &nodes[i];
        size_t count = 0;
        assert(sf_index_list_scratch(&n->index, "/", &count));
        assert(count == 2);
        int seen_a = 0, seen_b = 0;
        for (size_t f = 0; f < count; f++) {
            char path[256];
            const SfIndexEntry *e = &n->index.list[f];
            assert(e->name_len < 200);
            snprintf(path, sizeof path, "/%.*s", (int)e->name_len,
                     (const char *)e->name);
            size_t got_len = 0;
            assert(sf_index_read(&n->index, path, 0, got, (size_t)size,
                                 &got_len) == SF_INDEX_READ_OK &&
                   got_len == size);
            if (!memcmp(got, va, (size_t)size))
                seen_a = 1;
            else if (!memcmp(got, vb, (size_t)size))
                seen_b = 1;
            else
                assert(!"mixed file version");
        }
        assert(seen_a && seen_b);
        assert(sf_wal_close(&n->wal) && unlink(n->path) == 0);
    }
    free(base);
    free(va);
    free(vb);
    free(got);
}

static void run_seed(uint64_t seed, unsigned steps)
{
    rng = seed * UINT64_C(0x9e3779b97f4a7c15) | 1;
    seed_now = seed;
    memset(truth, 0, sizeof truth);
    for (unsigned i = 0; i < NODES; i++) {
        Node *n = &nodes[i];
        snprintf(n->path, sizeof n->path, "/tmp/semfs-conv-%u-XXXXXX", i);
        int fd = mkstemp(n->path);
        assert(fd >= 0 && close(fd) == 0 && unlink(n->path) == 0);
        open_node(i);
        for (unsigned j = 0; j < NODES; j++)
            cursor[i][j] = 1;
    }
    for (unsigned step = 0; step < steps; step++) {
        unsigned i = (unsigned)(next_random() % NODES);
        unsigned r = (unsigned)(next_random() % 100);
        if (r < 25) {
            local_write(i, step);
        } else if (r < 38) {
            local_delete(i);
        } else if (r < 50) {
            local_dir_op(i);
        } else if (r < 93) {
            unsigned j = (unsigned)(next_random() % NODES);
            if (j != i)
                (void)deliver(i, j, next_random() % 10 == 0);
        } else if (r < 97) {
            restart(i);
        } else {
            collect_tombstones();
        }
    }
    quiesce();
    check_converged();
    check_dirs_converged();
    for (unsigned i = 0; i < NODES; i++) {
        restart(i);
        assert(sf_wal_close(&nodes[i].wal) && unlink(nodes[i].path) == 0);
    }
}

int main(int argc, char **argv)
{
    unsigned seeds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 25;
    unsigned steps = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 300;
    test_multichunk_conflict();
    for (unsigned seed = 1; seed <= seeds; seed++)
        run_seed(seed, steps);
    printf("converge tests passed: %u seeds x %u steps, %u nodes; "
           "writes %u deletes %u dirs %u merged %u (noop %u) restarts %u "
           "gc %u compactions %u\n",
           seeds, steps, NODES, stats_writes, stats_deletes, stats_dirs,
           stats_merged, stats_noops, stats_restarts, stats_gc,
           stats_compactions);
    return 0;
}
