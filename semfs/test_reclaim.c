// Stage 5: v3 compaction keeps dead commits until the horizon and reclaim at
// a cut drops dead commits and unreachable chunks without changing heads.
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "index.h"
#include "wal.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

enum { NODES = 3, KEYS = 6, MAX_FILE = 200000 };

typedef struct {
    char path[64];
    SfWal wal;
    SfIndex index;
    uint64_t cursor[NODES];
    uint64_t durable_seq;
} Node;

typedef struct {
    bool present;
    uint64_t len;
    uint64_t hash;
} Snap;

static Node nodes[NODES];
static uint64_t rng = 1;

static uint64_t next_random(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static void fresh_file(char *path, const char *tag)
{
    snprintf(path, 64, "/tmp/semfs-reclaim-%s-XXXXXX", tag);
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

static void key_path(unsigned k, char *out)
{
    snprintf(out, 16, "/k%u", k);
}

static void open_node(unsigned i)
{
    Node *n = &nodes[i];
    assert(sf_wal_open(&n->wal, n->path, true, true));
    if (n->wal.next_seq == 1) {
        SfStamp ident = {100u + i, 0, 0};
        assert(sf_wal_append_stamped(&n->wal, &ident, SF_WAL_IDENT, NULL, 0,
                                     NULL, 0, NULL));
    }
    assert(sf_index_load(&n->index, &n->wal));
    n->index.gc_candidate = 0;
    n->durable_seq = n->wal.next_seq - 1;
}

static void deliver(unsigned i, unsigned j)
{
    static uint8_t record[SF_WAL_RECORD_MAX];
    Node *from = &nodes[j], *to = &nodes[i];
    while (to->cursor[j] < from->wal.next_seq) {
        uint64_t seq = to->cursor[j];
        size_t len = 0;
        assert(sf_wal_read(&from->wal, seq, record, sizeof record, &len));
        enum SfIndexRemote r = sf_index_commit_remote(&to->index, &to->wal,
                                                      record, len);
        assert(r != SF_INDEX_REMOTE_REJECTED);
        to->cursor[j]++;
    }
}

static void quiesce(void)
{
    bool moved = true;
    while (moved) {
        moved = false;
        for (unsigned i = 0; i < NODES; i++)
            for (unsigned j = 0; j < NODES; j++)
                if (i != j && nodes[i].cursor[j] < nodes[j].wal.next_seq) {
                    deliver(i, j);
                    moved = true;
                }
    }
}

static uint64_t hash_bytes(const uint8_t *p, size_t len)
{
    uint64_t h = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
}

static Snap snapshot_key(const Node *n, unsigned k)
{
    Snap s = {0, 0, 0};
    char path[16];
    key_path(k, path);
    uint64_t size = 0;
    if (!sf_index_size(&n->index, path, &size))
        return s;
    s.present = true;
    s.len = size;
    uint8_t *buf = malloc(size ? (size_t)size : 1);
    assert(buf);
    size_t got = 0;
    int rc = sf_index_read(&n->index, path, 0, buf, (size_t)size, &got);
    assert(rc == 0 && got == size);
    s.hash = hash_bytes(buf, got);
    free(buf);
    return s;
}

static void snapshot(const Node *n, Snap out[KEYS])
{
    for (unsigned k = 0; k < KEYS; k++)
        out[k] = snapshot_key(n, k);
}

static void check_snapshot(const Node *n, const Snap want[KEYS])
{
    for (unsigned k = 0; k < KEYS; k++) {
        Snap got = snapshot_key(n, k);
        assert(got.present == want[k].present && got.len == want[k].len &&
               got.hash == want[k].hash);
    }
}

static void random_write(unsigned i, unsigned step)
{
    Node *n = &nodes[i];
    unsigned k = (unsigned)(next_random() % KEYS);
    char path[16];
    key_path(k, path);
    uint64_t size = next_random() % 4 == 0
                        ? 70000 + next_random() % (MAX_FILE - 70000)
                        : 20 + next_random() % 400;
    uint8_t *data = malloc((size_t)size);
    assert(data);
    for (size_t j = 0; j < size; j++)
        data[j] = (uint8_t)(i * 31 + step * 7 + j);
    assert(sf_index_write(&n->index, &n->wal, path, 0, data, (size_t)size,
                          NULL));
    free(data);
}

static void random_delete(unsigned i)
{
    Node *n = &nodes[i];
    unsigned k = (unsigned)(next_random() % KEYS);
    char path[16];
    key_path(k, path);
    bool exists = false;
    if (!sf_index_exists(&n->index, path, &exists))
        return;
    if (exists)
        assert(sf_index_remove(&n->index, &n->wal, path, NULL));
}

static uint64_t file_size(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return (uint64_t)st.st_size;
}

// Runs semfsd --members and copies the cut digest into out.
// cmd.exe reads "./" as a switch and has no WIFEXITED; the paths hold no spaces.
#ifdef _WIN32
#define SEMFSD ".\\semfsd"
#define popen _popen
#define pclose _pclose
#define EXIT_CODE(st) (st)
#define OS_NULL "NUL"
#else
#define SEMFSD "./semfsd"
#define EXIT_CODE(st) (WIFEXITED(st) ? WEXITSTATUS(st) : -1)
#define OS_NULL "/dev/null"
#endif

static void members_cut(const char *path, char out[65])
{
    char cmd[300];
    snprintf(cmd, sizeof cmd, SEMFSD " --wal %.63s --members", path);
    FILE *p = popen(cmd, "r");
    assert(p);
    char line[256];
    out[0] = 0;
    while (fgets(line, sizeof line, p))
        if (!strncmp(line, "cut ", 4)) {
            assert(strlen(line + 4) >= 64);
            memcpy(out, line + 4, 64);
            out[64] = 0;
        }
    int st = pclose(p);
    assert(EXIT_CODE(st) == 0 && strlen(out) == 64);
}

static int reclaim_cmd(const char *path, const char *cut)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd,
             SEMFSD " --wal %.63s --reclaim %.64s >" OS_NULL " 2>&1", path, cut);
    int st = system(cmd);
    return EXIT_CODE(st);
}

static void test_horizon_compaction(void)
{
    char path[64];
    fresh_file(path, "horizon");
    SfWal wal;
    SfIndex index;
    sf_index_init(&index);
    assert(sf_wal_open(&wal, path, true, true));
    assert(sf_index_load(&index, &wal));
    index.gc_candidate = 0;
    uint64_t seq_u = 0, seq_v = 0, seq_w = 0;
    assert(sf_index_write(&index, &wal, "/k", 0, "aaa", 3, &seq_u));
    assert(sf_index_write(&index, &wal, "/k", 0, "bbbb", 4, &seq_v));
    assert(sf_index_write(&index, &wal, "/k", 0, "ccccc", 5, &seq_w));
    (void)seq_u;
    // Horizon 1 covers U, not dead V: V must stay a data record.
    SfStamp h = {0, 0, 1};
    assert(sf_wal_append_stamped(&wal, &h, SF_WAL_HORIZON, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    assert(sf_index_load(&index, &wal));
    assert(index.gc_horizon == 1);
    assert(sf_index_compact(&index, &wal, path));
    uint8_t rec[SF_WAL_RECORD_MAX];
    size_t len = 0;
    unsigned op = 0;
    assert(sf_wal_read(&wal, seq_v, rec, sizeof rec, &len) &&
           sf_wal_parse_record(rec, len, &op, NULL, NULL, NULL, NULL, NULL) &&
           op == SF_WAL_PUT);
    assert(sf_index_size(&index, "/k", &seq_w));
    uint8_t got[8];
    size_t ngot = 0;
    assert(sf_index_read(&index, "/k", 0, got, sizeof got, &ngot) == 0 &&
           ngot == 5 && !memcmp(got, "ccccc", 5));

    // Horizon 2 covers V. It says what this node has, not what its peers
    // have: V stays, and a delayed node ends with W alone.
    h.lamport = 2;
    assert(sf_wal_append_stamped(&wal, &h, SF_WAL_HORIZON, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, path, false, true));
    assert(sf_index_load(&index, &wal));
    assert(index.gc_horizon == 2);
    assert(sf_index_compact(&index, &wal, path));
    assert(sf_wal_read(&wal, seq_v, rec, sizeof rec, &len) &&
           sf_wal_parse_record(rec, len, &op, NULL, NULL, NULL, NULL, NULL) &&
           op == SF_WAL_PUT && rec[4] == 3);
    assert(sf_index_read(&index, "/k", 0, got, sizeof got, &ngot) == 0 &&
           ngot == 5 && !memcmp(got, "ccccc", 5));

    char delayed_path[64];
    fresh_file(delayed_path, "delayed");
    SfWal dwal;
    SfIndex dindex;
    sf_index_init(&dindex);
    assert(sf_wal_open(&dwal, delayed_path, true, true));
    assert(sf_index_load(&dindex, &dwal));
    dindex.gc_candidate = 0;
    for (uint64_t seq = 1; seq < wal.next_seq; seq++) {
        assert(sf_wal_read(&wal, seq, rec, sizeof rec, &len));
        enum SfIndexRemote r = sf_index_commit_remote(&dindex, &dwal, rec,
                                                      len);
        assert(r != SF_INDEX_REMOTE_REJECTED);
    }
    ngot = 0;
    assert(sf_index_read(&dindex, "/k", 0, got, sizeof got, &ngot) == 0 &&
           ngot == 5 && !memcmp(got, "ccccc", 5));
    sf_index_free(&index);
    assert(sf_wal_close(&wal) && unlink(path) == 0);
    sf_index_free(&dindex);
    assert(sf_wal_close(&dwal) && unlink(delayed_path) == 0);
}

static void start_nodes(void)
{
    for (unsigned i = 0; i < NODES; i++) {
        fresh_file(nodes[i].path, "node");
        open_node(i);
        for (unsigned j = 0; j < NODES; j++)
            nodes[i].cursor[j] = 1;
    }
}

static void stop_nodes(void)
{
    for (unsigned i = 0; i < NODES; i++) {
        sf_index_free(&nodes[i].index);
        assert(sf_wal_close(&nodes[i].wal) && unlink(nodes[i].path) == 0);
    }
}

// What a node logs when it collects its tombstones up to lamport.
static void collect_at(Node *n, uint64_t lamport)
{
    SfStamp h = {0, 0, lamport};
    assert(sf_wal_append_stamped(&n->wal, &h, SF_WAL_HORIZON, NULL, 0, NULL, 0,
                                 NULL));
    assert(sf_index_load(&n->index, &n->wal));
    n->index.gc_candidate = 0;
}

// Deletes collected and compacted here still reach a peer that has not had
// them: nothing deleted comes back there.
static void test_compact_lagging_peer(void)
{
    static const uint8_t tag[] = "t/y\0old";
    start_nodes();
    Node *a = &nodes[0], *b = &nodes[1];
    assert(sf_index_write(&a->index, &a->wal, "/x", 0, "1", 1, NULL) &&
           sf_index_write(&a->index, &a->wal, "/y", 0, "1", 1, NULL) &&
           sf_index_write(&a->index, &a->wal, "/z", 0, "1", 1, NULL) &&
           sf_index_commit(&a->index, &a->wal, SF_WAL_PUT, tag, 7, NULL, 0,
                           NULL));
    deliver(1, 0);
    // The last delete is kept anyway, for the watermark.
    assert(sf_index_remove(&a->index, &a->wal, "/x", NULL) &&
           sf_index_commit(&a->index, &a->wal, SF_WAL_DELETE, tag, 7, NULL, 0,
                           NULL) &&
           sf_index_remove(&a->index, &a->wal, "/z", NULL));
    collect_at(a, a->index.lamport);
    assert(sf_index_compact(&a->index, &a->wal, a->path));
    deliver(1, 0);
    for (unsigned i = 0; i < 2; i++) {
        bool is_dir;
        assert(!sf_index_exists(&nodes[i].index, "/x", &is_dir) &&
               sf_index_exists(&nodes[i].index, "/y", &is_dir));
        const SfIndex *index = &nodes[i].index;
        for (uint32_t j = 0; j < index->entry_count; j++)
            assert(!index->slots[j].live ||
                   index->keys[index->slots[j].key_off] != 't');
    }
    assert(sf_index_vv(&a->index, 100) == sf_index_vv(&b->index, 100));
    stop_nodes();
}

// A rename accepted near the memory cap stays under it, or the log would not
// load again: old name collected here, new name with a full head list.
static void test_rename_under_cap(void)
{
    start_nodes();
    Node *a = &nodes[0], *b = &nodes[1], *c = &nodes[2];
    assert(sf_index_write(&a->index, &a->wal, "/a", 0, "v", 1, NULL));
    deliver(2, 0);
    assert(sf_index_remove(&c->index, &c->wal, "/a", NULL));
    uint64_t gone = c->index.lamport;
    assert(sf_index_write(&c->index, &c->wal, "/b", 0, "c", 1, NULL) &&
           sf_index_write(&a->index, &a->wal, "/b", 0, "a", 1, NULL));
    deliver(1, 0);
    deliver(1, 2);
    collect_at(b, gone);
    assert(sf_index_rename(&a->index, &a->wal, "/a", "/b", NULL, NULL));
    uint64_t seq = b->cursor[0], tip = b->wal.next_seq, used;
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    unsigned accepted = 0, refused = 0;
    assert(seq == a->wal.next_seq - 1 &&
           sf_wal_read(&a->wal, seq, record, sizeof record, &len));
    used = b->index.mem_used;
    for (uint64_t room = 0; room < 2048; room += 32) {
        b->index.mem_cap = used + room;
        if (sf_index_commit_remote(&b->index, &b->wal, record, len) !=
            SF_INDEX_REMOTE_APPLIED) {
            refused++;
            assert(b->wal.next_seq == tip && b->index.mem_used == used);
            continue;
        }
        accepted++;
        assert(b->index.mem_used <= b->index.mem_cap);
        assert(sf_wal_truncate(&b->wal, tip));
        b->index.mem_cap = UINT64_C(64) << 20;
        assert(sf_index_load(&b->index, &b->wal));
        b->index.gc_candidate = 0;
        used = b->index.mem_used;
    }
    assert(accepted && refused);
    stop_nodes();
}

static void test_reclaim_cut(void)
{
    for (unsigned i = 0; i < NODES; i++) {
        memset(&nodes[i], 0, sizeof nodes[i]);
        fresh_file(nodes[i].path, "cut");
        open_node(i);
        for (unsigned j = 0; j < NODES; j++)
            nodes[i].cursor[j] = 1;
    }
    for (unsigned step = 0; step < 100; step++) {
        unsigned i = (unsigned)(next_random() % NODES);
        if (next_random() % 5 == 0)
            random_delete(i);
        else
            random_write(i, step);
        if (next_random() % 3 == 0) {
            unsigned j = (unsigned)(next_random() % NODES);
            if (i != j)
                deliver(i, j);
        }
    }
    quiesce();
    Snap want[KEYS];
    snapshot(&nodes[0], want);
    for (unsigned i = 1; i < NODES; i++)
        check_snapshot(&nodes[i], want);

    char cut[NODES][65];
    uint64_t before[NODES];
    for (unsigned i = 0; i < NODES; i++) {
        before[i] = file_size(nodes[i].path);
        assert(sf_wal_close(&nodes[i].wal));
        members_cut(nodes[i].path, cut[i]);
        if (i)
            assert(!strcmp(cut[i], cut[0]));
    }

    // A node with a different cut refuses to reclaim.
    char other_path[64];
    fresh_file(other_path, "other");
    SfWal owal;
    assert(sf_wal_open(&owal, other_path, true, true));
    SfStamp ident = {999, 0, 0};
    assert(sf_wal_append_stamped(&owal, &ident, SF_WAL_IDENT, NULL, 0, NULL,
                                 0, NULL));
    assert(sf_wal_close(&owal));
    char other_cut[65];
    members_cut(other_path, other_cut);
    assert(strcmp(other_cut, cut[0]) != 0);
    uint64_t other_before = file_size(other_path);
    assert(reclaim_cmd(other_path, cut[0]) != 0);
    assert(file_size(other_path) == other_before);
    assert(sf_wal_open(&owal, other_path, false, true));
    SfIndex oindex;
    sf_index_init(&oindex);
    assert(sf_index_load(&oindex, &owal));
    sf_index_free(&oindex);
    assert(sf_wal_close(&owal) && unlink(other_path) == 0);

    uint64_t total_before = 0, total_after = 0;
    for (unsigned i = 0; i < NODES; i++) {
        total_before += before[i];
        assert(reclaim_cmd(nodes[i].path, cut[0]) == 0);
        total_after += file_size(nodes[i].path);
        open_node(i);
        check_snapshot(&nodes[i], want);
        for (unsigned j = 0; j < NODES; j++)
            nodes[i].cursor[j] = nodes[j].wal.next_seq;
    }
    assert(total_after < total_before);

    // Keep working after reclaim: new writes converge on every node.
    for (unsigned step = 0; step < 30; step++) {
        unsigned i = (unsigned)(next_random() % NODES);
        random_write(i, 1000 + step);
        if (step % 2)
            deliver((i + 1) % NODES, i);
    }
    quiesce();
    Snap after[KEYS];
    snapshot(&nodes[0], after);
    for (unsigned i = 1; i < NODES; i++)
        check_snapshot(&nodes[i], after);

    for (unsigned i = 0; i < NODES; i++) {
        assert(sf_wal_close(&nodes[i].wal));
        unlink(nodes[i].path);
    }
}

// Renames, deletes and rewrites of the same names, over v2 and v3 records.
// Each history must reclaim, and compact once a horizon covers it.
static void test_rename_histories(void)
{
    // w write, v v2 write, m rename, r remove, d mkdir
    static const char *const histories[] = {
        "w/a m/a/b w/b",           "w/a m/a/b w/b w/b",
        "w/a m/a/b r/b w/b",       "v/a w/a m/a/b",
        "v/a w/a r/a",             "d/a m/a/b d/a r/b",
        "w/a m/a/b w/a w/a",       "w/a m/a/b w/c m/c/a w/b w/b",
    };
    for (unsigned i = 0; i < 2 * sizeof histories / sizeof *histories; i++) {
        bool reclaim = i % 2;
        char path[64];
        fresh_file(path, "hist");
        SfWal wal;
        static SfIndex index;
        sf_index_init(&index);
        assert(sf_wal_open(&wal, path, true, true));
        assert(sf_index_load(&index, &wal));
        index.gc_candidate = 0;
        for (const char *p = histories[i / 2]; *p; p += strcspn(p, " "),
                                                   p += *p == ' ') {
            char a[3] = {p[1], p[2], 0};
            if (*p == 'w')
                assert(sf_index_write(&index, &wal, a, 0, "new", 3, NULL));
            else if (*p == 'm') {
                char b[3] = {p[3], p[4], 0};
                assert(sf_index_rename(&index, &wal, a, b, NULL, NULL));
            } else if (*p == 'r')
                assert(sf_index_remove(&index, &wal, a, NULL));
            else if (*p == 'd')
                assert(sf_index_create(&index, &wal, a, true, NULL));
            else {
                uint8_t key[3] = {'p', p[1], p[2]};
                assert(sf_index_commit(&index, &wal, SF_WAL_PUT, key, 3,
                                       (const uint8_t *)"old", 3, NULL));
            }
        }
        bool was[3], is[3], dir;
        static const char *const names[3] = {"/a", "/b", "/c"};
        for (unsigned k = 0; k < 3; k++)
            was[k] = sf_index_exists(&index, names[k], &dir);
        if (reclaim) {
            assert(sf_index_reclaim(&index, &wal, path));
        } else {
            SfStamp h = {0, 0, index.lamport};
            assert(sf_wal_append_stamped(&wal, &h, SF_WAL_HORIZON, NULL, 0,
                                         NULL, 0, NULL));
            assert(sf_index_load(&index, &wal));
            assert(sf_index_compact(&index, &wal, path));
        }
        assert(sf_index_load(&index, &wal));
        for (unsigned k = 0; k < 3; k++)
            is[k] = sf_index_exists(&index, names[k], &dir);
        assert(!memcmp(was, is, sizeof was));
        sf_index_free(&index);
        assert(sf_wal_close(&wal) && unlink(path) == 0);
    }
}

int main(void)
{
    test_horizon_compaction();
    test_compact_lagging_peer();
    test_rename_under_cap();
    test_reclaim_cut();
    test_rename_histories();
    puts("reclaim tests passed");
    return 0;
}
