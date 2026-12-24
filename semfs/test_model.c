// Reference model checker for v3 versions, heads, conflict names and sync.
//
// 3-5 simulated nodes each use a real SfWal + SfIndex. Random local sessions,
// deletes, renames and operations on conflict names run on a node; random
// per-link deliveries replay logs in order; crashes cut each log back to its
// last durable point; compactions rewrite a log. A plain model (the set of
// held versions, heads by brute force, derived names) predicts every node's
// heads, listing and contents after every step.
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
#include <unistd.h>
#endif

enum {
    NODES_MAX = 5,
    MAX_REC = 4096,
    MAX_HELD = 2048,
    MAX_PATHS = 128,
    MAX_FILES = 128,
    MAX_HEADS = 64,
    MAX_NAME = 160,
    MAX_DATA = 256
};

typedef struct {
    bool used;
    char path[MAX_NAME];
    SfStamp stamp, base;
    bool has_base, live;
    char data[MAX_DATA];
    size_t len;
    uint64_t mtime;
    int kill_count;
    int kill_rec[SF_RENAME_KILLS_MAX];
} Record;

typedef struct {
    uint16_t rec;
    uint64_t seq;
} Held;

typedef struct {
    SfWal wal;
    SfIndex index;
    char path[64];
    uint64_t durable_seq;
    uint64_t cursor[NODES_MAX];
    Held held[MAX_HELD];
    unsigned held_count;
} Node;

typedef struct {
    char path[MAX_NAME + 8];
    char data[MAX_DATA];
    size_t len;
} MFile;

static Record records[MAX_REC];
static unsigned record_count;
static Node nodes[NODES_MAX];
static unsigned node_count;
static uint64_t rng;
static unsigned stats_steps, stats_commits, stats_deletes, stats_renames,
    stats_conflicts, stats_deliveries, stats_crashes, stats_compactions,
    stats_sessions;

static uint64_t next_random(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-model-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

static bool stamp_eq(const SfStamp *a, const SfStamp *b)
{
    return a->origin == b->origin && a->oseq == b->oseq &&
           a->lamport == b->lamport;
}

static int stamp_order(const SfStamp *a, const SfStamp *b)
{
    if (a->lamport != b->lamport)
        return a->lamport > b->lamport ? -1 : 1;
    if (a->origin != b->origin)
        return a->origin > b->origin ? -1 : 1;
    if (a->oseq != b->oseq)
        return a->oseq > b->oseq ? -1 : 1;
    return 0;
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

static uint32_t get_be32(const uint8_t *p)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++)
        v = v << 8 | p[i];
    return v;
}

static int find_record(const SfStamp *stamp)
{
    for (unsigned i = 0; i < record_count; i++)
        if (records[i].used && records[i].stamp.origin == stamp->origin &&
            records[i].stamp.oseq == stamp->oseq)
            return (int)i;
    return -1;
}

// Decodes a v3 commit/delete WAL record into the global record table.
static int decode_record(const uint8_t *bytes, size_t len)
{
    unsigned op = 0;
    const uint8_t *key = NULL, *value = NULL;
    size_t key_len = 0, value_len = 0;
    if (!sf_wal_parse_record(bytes, len, &op, NULL, &key, &key_len, &value,
                             &value_len))
        return -1;
    if (bytes[4] != 3)
        return -1;
    if (key_len < 3 || key[0] != 'p' ||
        (op != SF_WAL_PUT && op != SF_WAL_DELETE))
        return -1;
    SfStamp stamp;
    sf_wal_record_stamp(bytes, &stamp);
    int existing = find_record(&stamp);
    if (existing >= 0)
        return existing;
    assert(record_count < MAX_REC);
    Record *r = &records[record_count];
    memset(r, 0, sizeof *r);
    r->used = true;
    memcpy(r->path, key + 1, key_len - 1);
    r->path[key_len - 1] = 0;
    r->stamp = stamp;
    typedef struct {
        uint8_t kind;
        char path[MAX_NAME];
        SfStamp base;
    } Kill;
    Kill kills[SF_RENAME_KILLS_MAX];
    unsigned kill_count = 0;
    if (op == SF_WAL_PUT) {
        assert(value_len >= SF_VERSION_HEAD);
        r->len = (size_t)get_be64(value);
        r->mtime = get_be64(value + 8);
        unsigned flags = value[16];
        r->has_base = (flags & SF_VERSION_FLAG_BASE) != 0;
        assert(value[17] == 0);
        size_t at = SF_VERSION_HEAD;
        if (r->has_base) {
            r->base.origin = get_be32(value + at);
            r->base.oseq = get_be64(value + at + 4);
            r->base.lamport = get_be64(value + at + 12);
            at += SF_VERSION_BASE;
        }
        if (flags & SF_VERSION_FLAG_LEGACY)
            at += SF_VERSION_LEGACY;
        if (flags & SF_VERSION_FLAG_GENERATION)
            at += SF_VERSION_GENERATION;
        if (flags & SF_VERSION_FLAG_RENAME) {
            kill_count = value[at++];
            assert(kill_count && kill_count <= SF_RENAME_KILLS_MAX);
            for (unsigned i = 0; i < kill_count; i++) {
                kills[i].kind = value[at];
                size_t plen = (size_t)value[at + 1] << 8 | value[at + 2];
                assert(plen && plen < MAX_NAME);
                memcpy(kills[i].path, value + at + 3, plen);
                kills[i].path[plen] = 0;
                size_t bp = at + 3 + plen;
                kills[i].base.origin = get_be32(value + bp);
                kills[i].base.oseq = get_be64(value + bp + 4);
                kills[i].base.lamport = get_be64(value + bp + 12);
                at += SF_RENAME_KILL_FIXED + plen;
            }
        }
        assert(at + r->len == value_len && r->len <= MAX_DATA);
        memcpy(r->data, value + at, r->len);
        r->live = true;
    } else {
        r->live = false;
        if (value_len >= 20) {
            r->has_base = true;
            r->base.origin = get_be32(value);
            r->base.oseq = get_be64(value + 4);
            r->base.lamport = get_be64(value + 12);
            assert(value_len == 20 || value_len == 40);
        } else {
            assert(value_len == 0);
        }
    }
    int primary = (int)record_count++;
    r = &records[primary];
    for (unsigned i = 0; i < kill_count; i++) {
        assert(record_count < MAX_REC);
        Record *k = &records[record_count];
        memset(k, 0, sizeof *k);
        k->used = true;
        snprintf(k->path, sizeof k->path, "%s", kills[i].path);
        k->stamp = stamp;
        k->has_base = true;
        k->base = kills[i].base;
        k->live = false;
        r->kill_rec[i] = record_count++;
        r->kill_count++;
    }
    return primary;
}

static bool held_has(const Node *n, int rec)
{
    for (unsigned i = 0; i < n->held_count; i++)
        if (n->held[i].rec == (uint16_t)rec)
            return true;
    return false;
}

static void add_held(Node *n, int rec, uint64_t seq)
{
    if (rec < 0 || held_has(n, rec))
        return;
    assert(n->held_count < MAX_HELD);
    n->held[n->held_count].rec = (uint16_t)rec;
    n->held[n->held_count].seq = seq;
    n->held_count++;
}

static void capture_new(Node *n, uint64_t before_seq)
{
    static uint8_t bytes[SF_WAL_RECORD_MAX];
    for (uint64_t seq = before_seq; seq < n->wal.next_seq; seq++) {
        size_t len = 0;
        assert(sf_wal_read(&n->wal, seq, bytes, sizeof bytes, &len));
        int rec = decode_record(bytes, len);
        if (rec >= 0)
            add_held(n, rec, seq);
    }
}

static void node_open(Node *n)
{
    assert(sf_wal_open(&n->wal, n->path, false, true));
    assert(sf_index_load(&n->index, &n->wal));
    n->index.gc_candidate = 0;
}

static void crash_node(unsigned ni)
{
    Node *n = &nodes[ni];
    if (n->durable_seq < n->wal.next_seq - 1)
        assert(sf_wal_truncate(&n->wal, n->durable_seq + 1));
    assert(sf_wal_close(&n->wal));
    node_open(n);
    unsigned keep = 0;
    for (unsigned i = 0; i < n->held_count; i++)
        if (n->held[i].seq <= n->durable_seq)
            n->held[keep++] = n->held[i];
    n->held_count = keep;
    // A restarted node reads every peer and sends its log from seq 1 again.
    for (unsigned j = 0; j < node_count; j++) {
        if (j == ni)
            continue;
        nodes[ni].cursor[j] = 1;
        nodes[j].cursor[ni] = 1;
    }
    stats_crashes++;
}

static int held_action(const Node *n, unsigned i, unsigned k)
{
    const Record *r = &records[n->held[i].rec];
    if (k == 0)
        return n->held[i].rec;
    if (k - 1 < (unsigned)r->kill_count)
        return r->kill_rec[k - 1];
    return -1;
}

static unsigned held_actions(const Node *n, unsigned i)
{
    return 1 + (unsigned)records[n->held[i].rec].kill_count;
}

static unsigned path_heads(const Node *n, const char *path, int *heads)
{
    int list[MAX_HEADS];
    unsigned count = 0;
    for (unsigned i = 0; i < n->held_count; i++) {
        for (unsigned k = 0; k < held_actions(n, i); k++) {
            int rec = held_action(n, i, k);
            const Record *r = &records[rec];
            if (strcmp(r->path, path))
                continue;
            bool killed = false;
            for (unsigned j = 0; j < n->held_count && !killed; j++) {
                for (unsigned m = 0; m < held_actions(n, j) && !killed; m++) {
                    const Record *b = &records[held_action(n, j, m)];
                    if (!b->has_base || strcmp(b->path, path))
                        continue;
                    if (stamp_eq(&b->base, &r->stamp))
                        killed = true;
                }
            }
            if (!killed) {
                assert(count < MAX_HEADS);
                list[count++] = rec;
            }
        }
    }
    for (unsigned i = 1; i < count; i++) {
        int item = list[i];
        unsigned j = i;
        while (j && stamp_order(&records[item].stamp,
                                &records[list[j - 1]].stamp) < 0) {
            list[j] = list[j - 1];
            j--;
        }
        list[j] = item;
    }
    memcpy(heads, list, count * sizeof *heads);
    return count;
}

static void format_digits(char *out, unsigned value)
{
    out[0] = (char)('0' + value / 10 % 10);
    out[1] = (char)('0' + value % 10);
}

static void format_utc(uint64_t mtime, char out[16])
{
    uint64_t days = mtime / 86400u;
    uint64_t sod = mtime % 86400u;
    if (days > UINT64_C(9999) * 366 * 1000) {
        memcpy(out, "99991231-235959", 16);
        return;
    }
    int64_t z = (int64_t)days + 719468;
    uint64_t era = (uint64_t)(z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - (int64_t)(era * 146097));
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned year = yoe + (unsigned)(era * 400);
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned day = doy - (153 * mp + 2) / 5 + 1;
    unsigned month = mp < 10 ? mp + 3 : mp - 9;
    year += month <= 2;
    if (year > 9999) {
        memcpy(out, "99991231-235959", 16);
        return;
    }
    unsigned hour = (unsigned)(sod / 3600), min = (unsigned)(sod / 60 % 60),
             sec = (unsigned)(sod % 60);
    out[0] = (char)('0' + year / 1000 % 10);
    out[1] = (char)('0' + year / 100 % 10);
    out[2] = (char)('0' + year / 10 % 10);
    out[3] = (char)('0' + year % 10);
    format_digits(out + 4, month);
    format_digits(out + 6, day);
    out[8] = '-';
    format_digits(out + 9, hour);
    format_digits(out + 11, min);
    format_digits(out + 13, sec);
    out[15] = 0;
}

static bool conflict_name(const Node *n, const char *path, const int *heads,
                          unsigned head_count, unsigned which, char *out,
                          size_t cap)
{
    (void)n;
    unsigned main_idx = head_count;
    for (unsigned i = 0; i < head_count; i++)
        if (records[heads[i]].live) {
            main_idx = i;
            break;
        }
    if (which >= head_count || which == main_idx || !records[heads[which]].live)
        return false;
    bool with_oseq = false;
    for (unsigned i = 0; i < head_count; i++) {
        if (i == main_idx || !records[heads[i]].live)
            continue;
        for (unsigned j = i + 1; j < head_count; j++) {
            if (j == main_idx || !records[heads[j]].live)
                continue;
            const Record *a = &records[heads[i]], *b = &records[heads[j]];
            if (a->mtime == b->mtime &&
                a->stamp.origin == b->stamp.origin)
                with_oseq = true;
        }
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t base_len = strlen(base);
    size_t stem_len = base_len;
    for (size_t i = base_len; i > 1; i--)
        if (base[i - 1] == '.') {
            stem_len = i - 1;
            break;
        }
    size_t ext_len = base_len - stem_len;
    const Record *h = &records[heads[which]];
    char ts[16];
    format_utc(h->mtime, ts);
    char suffix[96];
    int sl = with_oseq ? snprintf(suffix, sizeof suffix,
                                  ".sync-conflict-%s-%08x-%llu", ts,
                                  (unsigned)h->stamp.origin,
                                  (unsigned long long)h->stamp.oseq)
                       : snprintf(suffix, sizeof suffix,
                                  ".sync-conflict-%s-%08x", ts,
                                  (unsigned)h->stamp.origin);
    if (sl < 0 || (size_t)sl >= sizeof suffix)
        return false;
    size_t limit = cap - 1;
    if (limit > 255)
        limit = 255;
    if ((size_t)sl + ext_len > limit)
        return false;
    size_t max_stem = limit - (size_t)sl - ext_len;
    size_t keep = stem_len < max_stem ? stem_len : max_stem;
    const char *slash = strrchr(path, '/');
    size_t parent_len = slash ? (size_t)(slash - path) : 0;
    if (parent_len + 1 + keep + (size_t)sl + ext_len + 1 > cap)
        return false;
    memcpy(out, path, parent_len);
    size_t at = parent_len;
    if (parent_len != 1)
        out[at++] = '/';
    memcpy(out + at, base, keep);
    at += keep;
    memcpy(out + at, suffix, (size_t)sl);
    at += (size_t)sl;
    memcpy(out + at, base + stem_len, ext_len);
    at += ext_len;
    out[at] = 0;
    return true;
}

static unsigned model_paths(const Node *n, char paths[MAX_PATHS][MAX_NAME])
{
    unsigned count = 0;
    for (unsigned i = 0; i < n->held_count; i++) {
        for (unsigned k = 0; k < held_actions(n, i); k++) {
            const char *p = records[held_action(n, i, k)].path;
            bool seen = false;
            for (unsigned j = 0; j < count && !seen; j++)
                seen = !strcmp(paths[j], p);
            if (!seen) {
                assert(count < MAX_PATHS);
                snprintf(paths[count++], MAX_NAME, "%s", p);
            }
        }
    }
    return count;
}

static unsigned model_files(const Node *n, MFile *files)
{
    char paths[MAX_PATHS][MAX_NAME];
    unsigned np = model_paths(n, paths);
    char real[MAX_FILES][MAX_NAME];
    unsigned nreal = 0;
    int heads[MAX_HEADS];
    for (unsigned p = 0; p < np; p++) {
        unsigned nh = path_heads(n, paths[p], heads);
        unsigned main_idx = nh;
        for (unsigned i = 0; i < nh; i++)
            if (records[heads[i]].live) {
                main_idx = i;
                break;
            }
        if (main_idx < nh) {
            assert(nreal < MAX_FILES);
            snprintf(real[nreal], MAX_NAME, "%.*s", MAX_NAME - 1, paths[p]);
            assert(nreal < MAX_FILES);
            MFile *f = &files[nreal++];
            snprintf(f->path, sizeof f->path, "%.*s",
                     (int)sizeof f->path - 1, paths[p]);
            const Record *r = &records[heads[main_idx]];
            f->len = r->len;
            memcpy(f->data, r->data, r->len);
        }
    }
    unsigned nf = nreal;
    for (unsigned p = 0; p < np; p++) {
        unsigned nh = path_heads(n, paths[p], heads);
        for (unsigned i = 0; i < nh; i++) {
            if (!records[heads[i]].live)
                continue;
            char derived[MAX_NAME + 8];
            if (!conflict_name(n, paths[p], heads, nh, i, derived,
                               sizeof derived))
                continue;
            bool hidden = false;
            for (unsigned k = 0; k < nreal && !hidden; k++)
                hidden = !strcmp(real[k], derived);
            if (hidden)
                continue;
            assert(nf < MAX_FILES);
            MFile *f = &files[nf++];
            snprintf(f->path, sizeof f->path, "%s", derived);
            const Record *r = &records[heads[i]];
            f->len = r->len;
            memcpy(f->data, r->data, r->len);
            if (strstr(derived, ".sync-conflict-"))
                stats_conflicts++;
        }
    }
    return nf;
}

static const SfIndexSlot *find_p_slot(const Node *n, const char *path)
{
    size_t plen = strlen(path);
    for (uint32_t i = 0; i < n->index.entry_count; i++) {
        const SfIndexSlot *slot = &n->index.slots[i];
        if (slot->key_len == plen + 1 &&
            n->index.keys[slot->key_off] == 'p' &&
            !memcmp(n->index.keys + slot->key_off + 1, path, plen))
            return slot;
    }
    return NULL;
}

static void check_node(unsigned ni)
{
    Node *n = &nodes[ni];
    static MFile files[MAX_FILES];
    unsigned nf = model_files(n, files);
    // Compare every real p slot's heads with the brute-force model.
    for (uint32_t i = 0; i < n->index.entry_count; i++) {
        const SfIndexSlot *slot = &n->index.slots[i];
        if (slot->key_len < 3 || n->index.keys[slot->key_off] != 'p')
            continue;
        char path[MAX_NAME];
        size_t plen = slot->key_len - 1;
        assert(plen < sizeof path);
        memcpy(path, n->index.keys + slot->key_off + 1, plen);
        path[plen] = 0;
        int heads[MAX_HEADS];
        unsigned nh = path_heads(n, path, heads);
        assert(slot->head_count == nh);
        for (unsigned h = 0; h < nh; h++) {
            const SfHead *rh = &slot->heads[h];
            const Record *mr = &records[heads[h]];
            assert(rh->stamp.origin == mr->stamp.origin &&
                   rh->stamp.oseq == mr->stamp.oseq &&
                   rh->stamp.lamport == mr->stamp.lamport &&
                   rh->live == mr->live && rh->size ==
                       (mr->live ? mr->len : 0));
        }
    }
    // Every model head must exist in a real slot.
    char paths[MAX_PATHS][MAX_NAME];
    unsigned np = model_paths(n, paths);
    for (unsigned p = 0; p < np; p++) {
        int heads[MAX_HEADS];
        unsigned nh = path_heads(n, paths[p], heads);
        if (!nh)
            continue;
        const SfIndexSlot *slot = find_p_slot(n, paths[p]);
        assert(slot && slot->head_count == nh);
    }
    // Listing and contents.
    static char names[256][MAX_NAME];
    // sf_index_list_scratch owns its buffer; copy names before further calls.
    size_t count = 0;
    assert(sf_index_list_scratch(&n->index, "/", &count));
    assert(count <= 256);
    for (size_t i = 0; i < count; i++) {
        const SfIndexEntry *e = &n->index.list[i];
        assert(e->name_len < MAX_NAME);
        memcpy(names[i], e->name, e->name_len);
        names[i][e->name_len] = 0;
        assert(e->type == SF_INDEX_FILE);
    }
    assert(count == nf);
    for (unsigned i = 0; i < nf; i++) {
        const MFile *f = &files[i];
        const char *name = f->path;
        if (name[0] == '/')
            name++;
        bool found = false;
        for (size_t k = 0; k < count; k++)
            if (!strcmp(names[k], name))
                found = true;
        assert(found);
        const uint8_t *v = NULL;
        size_t vl = 0;
        assert(sf_index_lookup(&n->index, f->path, &v, &vl) &&
               vl == f->len && (vl == 0 || !memcmp(v, f->data, vl)));
    }
}

static void check_all(void)
{
    for (unsigned i = 0; i < node_count; i++)
        check_node(i);
}

static void record_new_records(Node *n, uint64_t before, bool durable)
{
    capture_new(n, before);
    if (durable)
        n->durable_seq = n->wal.next_seq - 1;
}

static unsigned model_choose_path(const Node *n, char *out, bool allow_new,
                                  unsigned step)
{
    static MFile files[MAX_FILES];
    unsigned nf = model_files(n, files);
    unsigned choices = nf + (allow_new ? 1 : 0);
    if (!choices)
        return 0;
    unsigned pick = (unsigned)(next_random() % choices);
    if (pick == nf) {
        snprintf(out, MAX_NAME + 8, "/new%u", step);
        return 1;
    }
    snprintf(out, MAX_NAME + 8, "%s", files[pick].path);
    return 1;
}

static void local_write_session(unsigned ni, unsigned step)
{
    Node *n = &nodes[ni];
    char path[MAX_NAME + 8];
    if (!model_choose_path(n, path, true, step))
        return;
    char data[64];
    size_t len = 1 + (size_t)(next_random() % 20);
    for (size_t i = 0; i < len; i++)
        data[i] = (char)('a' + (step + i) % 26);
    uint64_t before = n->wal.next_seq;
    bool commit = next_random() % 5 != 0;
    uint64_t off = next_random() % 8;
    bool ok = sf_index_stage_write(&n->index, &n->wal, path, off, data, len);
    if (ok && commit && next_random() % 2) {
        char more[8];
        memset(more, 'Z', sizeof more);
        ok = sf_index_stage_write(&n->index, &n->wal, path, off + len, more,
                                  sizeof more);
    }
    if (ok && commit)
        ok = sf_index_session_commit(&n->index, &n->wal, path);
    if (!ok) {
        // Failed writes can still have appended materialize records; treat
        // them as non-durable additions and cut the log like a crash.
        capture_new(n, before);
        crash_node(ni);
        return;
    }
    record_new_records(n, before, commit);
    stats_sessions++;
    if (commit)
        stats_commits++;
    else
        crash_node(ni); // uncommitted session lost on crash
}

static void local_delete(unsigned ni)
{
    Node *n = &nodes[ni];
    char path[MAX_NAME + 8];
    if (!model_choose_path(n, path, false, 0))
        return;
    uint64_t before = n->wal.next_seq;
    bool ok = sf_index_remove(&n->index, &n->wal, path, NULL);
    if (!ok)
        return;
    record_new_records(n, before, true);
    stats_deletes++;
}

static void local_rename(unsigned ni, unsigned step)
{
    Node *n = &nodes[ni];
    char from[MAX_NAME + 8], to[MAX_NAME + 8];
    if (!model_choose_path(n, from, false, 0))
        return;
    if (next_random() % 2) {
        if (!model_choose_path(n, to, false, 0))
            return;
        if (!strcmp(from, to))
            return;
    } else {
        snprintf(to, sizeof to, "/ren%u", step);
    }
    uint64_t before = n->wal.next_seq;
    bool ok = sf_index_rename(&n->index, &n->wal, from, to, NULL, NULL);
    if (!ok)
        return;
    record_new_records(n, before, true);
    stats_renames++;
}

static void deliver_one(unsigned to_i, unsigned from_i)
{
    Node *to = &nodes[to_i], *from = &nodes[from_i];
    uint64_t seq = to->cursor[from_i];
    if (seq >= from->wal.next_seq)
        return;
    static uint8_t bytes[SF_WAL_RECORD_MAX];
    size_t len = 0;
    assert(sf_wal_read(&from->wal, seq, bytes, sizeof bytes, &len));
    int rec = decode_record(bytes, len);
    uint64_t before = to->wal.next_seq;
    enum SfIndexRemote r =
        sf_index_commit_remote(&to->index, &to->wal, bytes, len);
    assert(r != SF_INDEX_REMOTE_REJECTED);
    if (r == SF_INDEX_REMOTE_APPLIED) {
        if (rec >= 0) {
            assert(to->wal.next_seq == before + 1);
            add_held(to, rec, before);
        }
        stats_deliveries++;
    } else if (rec < 0 && to->wal.next_seq != before) {
        assert(to->wal.next_seq == before + 1);
    }
    to->cursor[from_i]++;
}

static void quiesce(void)
{
    bool moved = true;
    while (moved) {
        moved = false;
        for (unsigned i = 0; i < node_count; i++)
            for (unsigned j = 0; j < node_count; j++)
                if (i != j) {
                    uint64_t before = nodes[i].cursor[j];
                    deliver_one(i, j);
                    if (nodes[i].cursor[j] != before)
                        moved = true;
                }
    }
}

static void local_compact(unsigned ni)
{
    Node *n = &nodes[ni];
    assert(sf_index_compact(&n->index, &n->wal, n->path));
    stats_compactions++;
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

static void expect_same_root_listing(const SfIndex *a, const SfIndex *b)
{
    SfIndexEntry ea[32], eb[32];
    size_t na = 0, nb = 0;
    bool oka = sf_index_list(a, "/", ea, 32, &na);
    bool okb = sf_index_list(b, "/", eb, 32, &nb);
    assert(oka == okb && na == nb);
    for (size_t i = 0; i < na; i++)
        assert(ea[i].type == eb[i].type && ea[i].name_len == eb[i].name_len &&
               !memcmp(ea[i].name, eb[i].name, ea[i].name_len));
}

typedef struct {
    SfWal wal;
    SfIndex index;
    char file[64];
} RaceNode;

static void race_open(RaceNode *n, const char *tag, unsigned id)
{
    snprintf(n->file, sizeof n->file, "/tmp/semfs-race-%s-%u-XXXXXX", tag, id);
    int fd = mkstemp(n->file);
    assert(fd >= 0 && close(fd) == 0 && unlink(n->file) == 0);
    assert(sf_wal_open(&n->wal, n->file, true, true));
    sf_index_init(&n->index);
    assert(sf_index_load(&n->index, &n->wal));
}

static void race_close(RaceNode *n)
{
    assert(sf_wal_close(&n->wal));
    sf_index_free(&n->index);
    assert(unlink(n->file) == 0);
}

static void race_copy(RaceNode *from, RaceNode *to, uint64_t start,
                      uint64_t end)
{
    static uint8_t bytes[SF_WAL_RECORD_MAX];
    for (uint64_t seq = start; seq < end; seq++) {
        size_t len = 0;
        assert(sf_wal_read(&from->wal, seq, bytes, sizeof bytes, &len));
        enum SfIndexRemote r =
            sf_index_commit_remote(&to->index, &to->wal, bytes, len);
        assert(r != SF_INDEX_REMOTE_REJECTED);
    }
}

static void race_reopen(RaceNode *n)
{
    assert(sf_wal_close(&n->wal));
    sf_index_free(&n->index);
    assert(sf_wal_open(&n->wal, n->file, false, false));
    sf_index_init(&n->index);
    assert(sf_index_load(&n->index, &n->wal));
}

static void expect_same_dir_state(RaceNode *a, RaceNode *b, const char *path)
{
    DirState sa = dir_state(&a->index, path);
    DirState sb = dir_state(&b->index, path);
    assert(!memcmp(&sa, &sb, sizeof sa));
    expect_same_root_listing(&a->index, &b->index);
}

static void directory_race_once(unsigned kind)
{
    RaceNode base, a, b, ab, ba;
    race_open(&base, "base", kind);
    race_open(&a, "a", kind);
    race_open(&b, "b", kind);
    race_open(&ab, "ab", kind);
    race_open(&ba, "ba", kind);
    assert(sf_index_create(&base.index, &base.wal, "/d", true, NULL));
    uint64_t base_end = base.wal.next_seq;
    race_copy(&base, &a, 1, base_end);
    race_copy(&base, &b, 1, base_end);
    race_copy(&base, &ab, 1, base_end);
    race_copy(&base, &ba, 1, base_end);
    uint64_t a_start = a.wal.next_seq, b_start = b.wal.next_seq;
    if (kind == 0) {
        assert(sf_index_remove(&a.index, &a.wal, "/d", NULL));
        assert(sf_index_rename(&b.index, &b.wal, "/d", "/e", NULL, NULL));
    } else if (kind == 1) {
        assert(sf_index_create(&a.index, &a.wal, "/n", true, NULL));
        assert(sf_index_rename(&b.index, &b.wal, "/d", "/n", NULL, NULL));
    } else {
        assert(sf_index_remove(&a.index, &a.wal, "/d", NULL));
        assert(sf_index_create(&a.index, &a.wal, "/d", true, NULL));
        assert(sf_index_rename(&b.index, &b.wal, "/d", "/e", NULL, NULL));
    }
    uint64_t a_end = a.wal.next_seq, b_end = b.wal.next_seq;
    race_copy(&a, &ab, a_start, a_end);
    race_copy(&b, &ab, b_start, b_end);
    race_copy(&b, &ba, b_start, b_end);
    race_copy(&a, &ba, a_start, a_end);
    static const char *paths[] = {"/d", "/e", "/n"};
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++)
        expect_same_dir_state(&ab, &ba, paths[i]);
    race_reopen(&ab);
    race_reopen(&ba);
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++)
        expect_same_dir_state(&ab, &ba, paths[i]);
    race_close(&base);
    race_close(&a);
    race_close(&b);
    race_close(&ab);
    race_close(&ba);
}

static void test_directory_races(void)
{
    for (unsigned kind = 0; kind < 3; kind++)
        directory_race_once(kind);
}

static void init_prefix_staples(void)
{
    // Each node starts with its fixed origin id (IDENT). Node origins are
    // seed-derived so runs are reproducible.
    for (unsigned i = 0; i < node_count; i++) {
        Node *n = &nodes[i];
        fresh_file(n->path);
        assert(sf_wal_open(&n->wal, n->path, true, true));
        SfStamp ident = {(uint32_t)(rng % 1000000u) + 1 + i, 0, 0};
        assert(sf_wal_append_stamped(&n->wal, &ident, SF_WAL_IDENT, NULL, 0,
                                     NULL, 0, NULL));
        assert(sf_index_load(&n->index, &n->wal));
        n->index.gc_candidate = 0;
        n->durable_seq = n->wal.next_seq - 1;
        n->held_count = 0;
        for (unsigned j = 0; j < NODES_MAX; j++)
            n->cursor[j] = 1;
    }
}

static void run_seed(unsigned seed, unsigned steps)
{
    rng = seed * UINT64_C(0x9e3779b97f4a7c15) | 1;
    node_count = 3 + (unsigned)(next_random() % 3);
    record_count = 0;
    memset(records, 0, sizeof records);
    init_prefix_staples();
    for (unsigned step = 0; step < steps; step++) {
        unsigned i = (unsigned)(next_random() % node_count);
        unsigned r = (unsigned)(next_random() % 100);
        if (r < 30)
            local_write_session(i, step);
        else if (r < 42)
            local_delete(i);
        else if (r < 55)
            local_rename(i, step);
        else if (r < 82) {
            unsigned j = (unsigned)(next_random() % node_count);
            if (j != i) {
                deliver_one(i, j);
                if (next_random() % 8 == 0)
                    deliver_one(i, j); // duplicate delivery
            }
        } else if (r < 92)
            crash_node(i);
        else if (r < 96) {
            for (unsigned k = 0; k < node_count; k++)
                check_node(k);
        } else
            local_compact(i);
        check_all();
        stats_steps++;
    }
    quiesce();
    check_all();
    // All nodes hold the same records and show the same files.
    static MFile first[MAX_FILES];
    unsigned nf = model_files(&nodes[0], first);
    for (unsigned i = 1; i < node_count; i++) {
        static MFile other[MAX_FILES];
        unsigned no = model_files(&nodes[i], other);
        assert(no == nf);
        for (unsigned k = 0; k < nf; k++) {
            bool found = false;
            for (unsigned j = 0; j < no; j++)
                if (!strcmp(first[k].path, other[j].path) &&
                    first[k].len == other[j].len &&
                    !memcmp(first[k].data, other[j].data, first[k].len))
                    found = true;
            assert(found);
        }
    }
    for (unsigned i = 0; i < node_count; i++)
        assert(sf_wal_close(&nodes[i].wal) && unlink(nodes[i].path) == 0);
}

int main(int argc, char **argv)
{
    unsigned seeds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 20;
    unsigned steps = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 120;
    test_directory_races();
    for (unsigned seed = 1; seed <= seeds; seed++)
        run_seed(seed, steps);
    printf("model tests passed: %u seeds x %u steps; sessions %u commits %u "
           "deletes %u renames %u conflicts %u deliveries %u crashes %u "
           "compactions %u\n",
           seeds, steps, stats_sessions, stats_commits, stats_deletes,
           stats_renames, stats_conflicts, stats_deliveries, stats_crashes,
           stats_compactions);
    return 0;
}
