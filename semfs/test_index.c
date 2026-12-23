#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "index.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static SfIndex index_state;
static void fresh(char *path);

static bool key_is(const SfIndexRef *ref, const char *text)
{
    return ref->len == strlen(text) &&
           !memcmp(ref->bytes, text, ref->len);
}

static bool child_is(const SfIndexEntry *entry, const char *name,
                     unsigned type)
{
    return entry->name_len == strlen(name) &&
           !memcmp(entry->name, name, entry->name_len) &&
           entry->type == type;
}

static void append_record(SfWal *wal, unsigned op, const uint8_t *key,
                          size_t key_len, const void *value,
                          size_t value_len, uint64_t expected)
{
    uint64_t seq = 0;
    assert(sf_wal_append(wal, op, key, key_len, value, value_len, &seq));
    assert(seq == expected);
}

static size_t path_key(uint8_t *key, const char *path)
{
    size_t len = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, len);
    return len + 1;
}

static size_t tag_key(uint8_t *key, const char *path, const char *tag)
{
    size_t path_len = strlen(path), tag_len = strlen(tag);
    key[0] = 't';
    memcpy(key + 1, path, path_len);
    key[1 + path_len] = 0;
    memcpy(key + 2 + path_len, tag, tag_len);
    return path_len + tag_len + 2;
}

static size_t edge_key(uint8_t *key, const char *from, const char *to)
{
    size_t from_len = strlen(from), to_len = strlen(to);
    key[0] = 'e';
    memcpy(key + 1, from, from_len);
    key[1 + from_len] = 0;
    memcpy(key + 2 + from_len, to, to_len);
    return from_len + to_len + 2;
}

static void put_path(SfWal *wal, const char *path, const char *value,
                     uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = path_key(key, path);
    append_record(wal, SF_WAL_PUT, key, len, value, strlen(value), expected);
}

static void delete_path(SfWal *wal, const char *path, uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = path_key(key, path);
    append_record(wal, SF_WAL_DELETE, key, len, NULL, 0, expected);
}

static void put_tag(SfWal *wal, const char *path, const char *tag,
                    unsigned op, uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = tag_key(key, path, tag);
    append_record(wal, op, key, len, NULL, 0, expected);
}

static void put_edge(SfWal *wal, const char *from, const char *to,
                     unsigned op, uint64_t expected)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t len = edge_key(key, from, to);
    append_record(wal, op, key, len, NULL, 0, expected);
}

static void expect_value(const char *path, const char *expected)
{
    const uint8_t *value = NULL;
    size_t len = 0;
    assert(sf_index_lookup(&index_state, path, &value, &len));
    assert(len == strlen(expected) && !memcmp(value, expected, len));
}

static void test_read_checks(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/x", 0, "abcdef", 6, NULL));
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/x", &size) && size == 6);
    uint8_t buf[8];
    size_t got = 0;
    assert(sf_index_read(&index_state, "/x", 2, buf, 3, &got) ==
               SF_INDEX_READ_OK &&
           got == 3 && !memcmp(buf, "cde", 3));
    assert(sf_index_read(&index_state, "/x", 10, buf, 3, &got) ==
               SF_INDEX_READ_OK &&
           got == 0);
    assert(sf_index_read(&index_state, "/missing", 0, buf, 3, &got) ==
           SF_INDEX_READ_MISSING);
    SfIndexSlot *slot = NULL;
    for (uint32_t i = 0; i < index_state.entry_count && !slot; i++) {
        SfIndexSlot *s = &index_state.slots[i];
        if (s->live && s->key_len == 3 &&
            !memcmp(index_state.keys + s->key_off, "p/x", 3))
            slot = s;
    }
    assert(slot);
    off_t at = (off_t)(slot->rec_off + SF_WAL_HEADER_V2 + 3);
    uint8_t byte = 0;
    assert(pread(wal.fd, &byte, 1, at) == 1);
    byte ^= 1;
    assert(pwrite(wal.fd, &byte, 1, at) == 1);
    assert(sf_index_read(&index_state, "/x", 0, buf, 6, &got) ==
           SF_INDEX_READ_IO);
    const uint8_t *value = NULL;
    size_t len = 0;
    assert(!sf_index_lookup(&index_state, "/x", &value, &len));
    assert(sf_index_size(&index_state, "/x", &size) && size == 6);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// Allocation failure at each growth point leaves the index and WAL unchanged.
static void test_alloc_failure(void)
{
    for (int fail = 0; fail < 2; fail++) {
        char tmp[32];
        fresh(tmp);
        SfWal wal;
        sf_index_init(&index_state);
        assert(sf_wal_open(&wal, tmp, true, true) &&
               sf_index_load(&index_state, &wal));
        char name[16];
        for (unsigned i = 0; i < 8; i++) {
            snprintf(name, sizeof name, "/a%u", i);
            assert(sf_index_write(&index_state, &wal, name, 0, "v", 1, NULL));
        }
        uint64_t tip = wal.next_seq;
        uint32_t entries = index_state.entry_count;
        uint32_t cap = index_state.slot_cap;
        sf_index_set_alloc_fail(&index_state, fail);
        assert(!sf_index_write(&index_state, &wal, "/full", 0, "x", 1, NULL));
        assert(index_state.entry_count == entries &&
               index_state.slot_cap == cap && wal.next_seq == tip);
        bool is_dir = false;
        assert(!sf_index_exists(&index_state, "/full", &is_dir));
        expect_value("/a0", "v");
        sf_index_set_alloc_fail(&index_state, -1);
        assert(sf_index_write(&index_state, &wal, "/full", 0, "x", 1, NULL));
        assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    }
    // Key arena growth, alone.
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/a", 0, "v", 1, NULL));
    char long_path[300];
    long_path[0] = '/';
    memset(long_path + 1, 'k', sizeof long_path - 2);
    long_path[sizeof long_path - 1] = 0;
    uint64_t tip = wal.next_seq;
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_write(&index_state, &wal, long_path, 0, "x", 1, NULL));
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, long_path, &is_dir));
    expect_value("/a", "v");
    assert(wal.next_seq == tip);
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_write(&index_state, &wal, long_path, 0, "x", 1, NULL));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

static void put_be64_test(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static void put_be32_test(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static void remote_v3(SfWal *target, uint32_t origin, uint64_t oseq,
                      uint64_t lamport, const char *path, const char *data,
                      size_t len, uint64_t mtime, bool has_base,
                      const SfStamp *base)
{
    char scratch[32];
    fresh(scratch);
    SfWal peer;
    assert(sf_wal_open(&peer, scratch, true, true));
    static uint8_t value[SF_WAL_VALUE_MAX];
    SfStamp legacy = {0, 0, 0};
    bool has_legacy = false;
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    for (uint32_t i = 0; i < index_state.entry_count; i++) {
        const SfIndexSlot *slot = &index_state.slots[i];
        if (slot->key_len != plen + 1 ||
            memcmp(index_state.keys + slot->key_off, key, plen + 1))
            continue;
        if (slot->has_v2_kill) {
            legacy = slot->v2_kill;
            has_legacy = true;
        }
        if (has_base)
            for (uint32_t h = 0; h < slot->head_count; h++)
                if (slot->heads[h].kind == 2 &&
                    slot->heads[h].stamp.origin == base->origin &&
                    slot->heads[h].stamp.oseq == base->oseq) {
                    legacy = *base;
                    has_legacy = true;
                }
    }
    size_t hdr = SF_VERSION_HEAD + (has_base ? SF_VERSION_BASE : 0) +
                 (has_legacy ? SF_VERSION_LEGACY : 0);
    assert(hdr + len <= sizeof value);
    put_be64_test(value, len);
    put_be64_test(value + 8, mtime);
    value[16] = (has_base ? SF_VERSION_FLAG_BASE : 0) |
                (has_legacy ? SF_VERSION_FLAG_LEGACY : 0);
    value[17] = 0;
    size_t at = SF_VERSION_HEAD;
    if (has_base) {
        put_be32_test(value + at, base->origin);
        put_be64_test(value + at + 4, base->oseq);
        put_be64_test(value + at + 12, base->lamport);
        at += SF_VERSION_BASE;
    }
    if (has_legacy) {
        put_be32_test(value + at, legacy.origin);
        put_be64_test(value + at + 4, legacy.oseq);
        put_be64_test(value + at + 12, legacy.lamport);
        at += SF_VERSION_LEGACY;
    }
    memcpy(value + at, data, len);
    SfStamp stamp = {origin, oseq, lamport};
    assert(sf_wal_append_version(&peer, 3, &stamp, SF_WAL_PUT, key, plen + 1,
                                 value, hdr + len, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t rlen = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &rlen));
    assert(sf_index_commit_remote(&index_state, target, record, rlen) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(scratch) == 0);
}

static void remote_v2(SfWal *target, uint32_t origin, uint64_t oseq,
                      uint64_t lamport, const char *path, const char *data,
                      size_t len)
{
    char scratch[32];
    fresh(scratch);
    SfWal peer;
    assert(sf_wal_open(&peer, scratch, true, true));
    uint8_t key[SF_WAL_KEY_MAX];
    size_t plen = strlen(path);
    key[0] = 'p';
    memcpy(key + 1, path, plen);
    SfStamp stamp = {origin, oseq, lamport};
    assert(sf_wal_append_version(&peer, 2, &stamp, SF_WAL_PUT, key, plen + 1,
                                 data, len, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t rlen = 0;
    assert(sf_wal_read(&peer, 1, record, sizeof record, &rlen));
    assert(sf_index_commit_remote(&index_state, target, record, rlen) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_close(&peer) && unlink(scratch) == 0);
}

typedef struct {
    char full[8][SF_WAL_KEY_MAX];
    char orig[8][SF_WAL_KEY_MAX];
    unsigned count;
} ConflictList;

static void collect_conflict(void *ctx, const char *derived, const char *path,
                             bool hidden, uint32_t origin, uint64_t oseq,
                             uint64_t mtime)
{
    (void)hidden, (void)origin, (void)oseq, (void)mtime;
    ConflictList *list = ctx;
    if (list->count >= 8 || strlen(derived) >= SF_WAL_KEY_MAX ||
        strlen(path) >= SF_WAL_KEY_MAX)
        return;
    strcpy(list->full[list->count], derived);
    strcpy(list->orig[list->count], path);
    list->count++;
}

static void test_conflicts(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v3(&wal, 101, 1, 1, "/dir/report.txt", "one", 3, 1000000000,
              false, NULL);
    remote_v3(&wal, 202, 1, 2, "/dir/report.txt", "two", 3, 1000000000,
              false, NULL);
    const char *c1 = "/dir/report.sync-conflict-20010909-014640-00000065.txt";
    const char *c2 = "/dir/report.sync-conflict-20010909-014640-000000ca.txt";
    expect_value("/dir/report.txt", "two");
    expect_value(c1, "one");
    // Main is the higher (lamport, origin): origin 202. Only origin 101's
    // conflict name exists; the other name is absent.
    const uint8_t *v = NULL;
    size_t vl = 0;
    assert(!sf_index_lookup(&index_state, c2, &v, &vl));
    bool is_dir = false;
    assert(sf_index_exists(&index_state, c1, &is_dir) && !is_dir);
    uint64_t size = 0;
    assert(sf_index_size(&index_state, c1, &size) && size == 3);
    uint8_t buf[4];
    size_t got = 0;
    assert(sf_index_read(&index_state, c1, 1, buf, 2, &got) ==
               SF_INDEX_READ_OK &&
           got == 2 && !memcmp(buf, "ne", 2));
    // A real path with the same name as a derived one hides it.
    remote_v3(&wal, 303, 1, 3, c1, "real", 4, 1000000000, false, NULL);
    expect_value(c1, "real");
    // Removing the real file exposes the derived conflict head again.
    assert(sf_index_remove(&index_state, &wal, c1, NULL));
    expect_value(c1, "one");
    // Remove the conflict head from /dir/report.txt through its derived name;
    // the shown head stays.
    assert(sf_index_remove(&index_state, &wal, c1, NULL));
    assert(!sf_index_exists(&index_state, c1, &is_dir));
    expect_value("/dir/report.txt", "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);

    // Writing to a conflict name materializes it as a real file first.
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v3(&wal, 101, 1, 1, "/w.txt", "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, "/w.txt", "two", 3, 1000000000, false, NULL);
    const char *wc = "/w.sync-conflict-20010909-014640-00000065.txt";
    assert(sf_index_stage_write(&index_state, &wal, wc, 1, "X", 1));
    assert(sf_index_session_commit(&index_state, &wal, wc));
    expect_value(wc, "oXe");
    expect_value("/w.txt", "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);

    // Delete of the shown name promotes the conflict head to that name.
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v3(&wal, 101, 1, 1, "/p.txt", "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, "/p.txt", "two", 3, 1000000000, false, NULL);
    assert(sf_index_remove(&index_state, &wal, "/p.txt", NULL));
    expect_value("/p.txt", "one");
    assert(!sf_index_exists(&index_state,
                            "/p.sync-conflict-20010909-014640-00000065.txt",
                            &is_dir));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);

    // Two extra heads with the same mtime and origin get -<oseq> appended.
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v3(&wal, 101, 1, 1, "/f", "a", 1, 1000000000, false, NULL);
    remote_v3(&wal, 101, 2, 2, "/f", "b", 1, 1000000000, false, NULL);
    remote_v3(&wal, 101, 3, 3, "/f", "c", 1, 1000000000, false, NULL);
    expect_value("/f", "c");
    expect_value("/f.sync-conflict-20010909-014640-00000065-1", "a");
    expect_value("/f.sync-conflict-20010909-014640-00000065-2", "b");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);

    // A long stem is cut so the whole name fits in 255 bytes.
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    char long_path[270], long_conflict[280];
    long_path[0] = '/';
    memset(long_path + 1, 'y', 250);
    memcpy(long_path + 251, ".txt", 5);
    remote_v3(&wal, 101, 1, 1, long_path, "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, long_path, "two", 3, 1000000000, false, NULL);
    SfIndexEntry entries[4];
    size_t count = 0;
    assert(sf_index_list(&index_state, "/", entries, 4, &count) && count == 2);
    int saw_long = 0, saw_main = 0;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].name_len == 255) {
            char check[256];
            memcpy(check, entries[i].name, 255);
            check[255] = 0;
            assert(strstr(check, ".sync-conflict-20010909-014640-00000065") !=
                   NULL);
            assert(!strcmp(check + 251, ".txt") || strstr(check, ".txt") != NULL);
            snprintf(long_conflict, sizeof long_conflict, "/%s", check);
            saw_long++;
        } else if (entries[i].name_len == strlen(long_path) - 1) {
            saw_main++;
        }
    }
    assert(saw_long == 1 && saw_main == 1);
    expect_value(long_conflict, "one");
    expect_value(long_path, "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// A legacy v2 base killed by v3 A then replaced by v3 B stays reconstructible
// across reclaim.
static void test_legacy_kill_reclaim(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v2(&wal, 101, 1, 1, "/chain", "v2", 2);
    SfStamp b2 = {101, 1, 1}, ba = {101, 2, 2};
    remote_v3(&wal, 101, 2, 2, "/chain", "A", 1, 1000, true, &b2);
    remote_v3(&wal, 101, 3, 3, "/chain", "B", 1, 1000, true, &ba);
    expect_value("/chain", "B");
    assert(sf_index_reclaim(&index_state, &wal, tmp));
    expect_value("/chain", "B");
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    expect_value("/chain", "B");
    remote_v2(&wal, 50, 1, 1, "/chain", "stale", 5);
    expect_value("/chain", "B");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// A file with v2 history keeps a legacy kill after its first v3 write, so
// removing it emits a 40-byte delete record that must validate and replay.
static void test_delete_v2_history(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v2(&wal, 101, 1, 1, "/upgraded", "old", 3);
    assert(sf_index_write(&index_state, &wal, "/upgraded", 0, "new", 3, NULL));
    assert(sf_index_remove(&index_state, &wal, "/upgraded", NULL));
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, "/upgraded", &is_dir));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(!sf_index_lookup(&index_state, "/upgraded", &value, &value_len));
    assert(!sf_index_exists(&index_state, "/upgraded", &is_dir));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Edits descended from a legacy v2 file keep only the current head across
// reclaim, not the replacement chain; dead intermediate chunks are dropped.
static void test_legacy_chain_reclaim(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v2(&wal, 101, 1, 1, "/chain", "base", 4);
    SfStamp base = {101, 1, 1};
    for (uint64_t i = 2; i <= 12; i++) {
        char body[16];
        snprintf(body, sizeof body, "v%llu", (unsigned long long)i);
        remote_v3(&wal, 101, i, i, "/chain", body, strlen(body), 1000, true,
                  &base);
        base = (SfStamp){101, i, i};
    }
    expect_value("/chain", "v12");
    assert(sf_index_reclaim(&index_state, &wal, tmp));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    expect_value("/chain", "v12");
    unsigned puts = 0;
    for (uint64_t seq = 1; seq < wal.next_seq; seq++) {
        static uint8_t rec[SF_WAL_RECORD_MAX];
        size_t len = 0;
        unsigned op = 0;
        const uint8_t *key = NULL;
        size_t kl = 0;
        assert(sf_wal_read(&wal, seq, rec, sizeof rec, &len) &&
               sf_wal_parse_record(rec, len, &op, NULL, &key, &kl, NULL,
                                   NULL));
        if (rec[4] == 3 && op == SF_WAL_PUT && kl == 7 &&
            !memcmp(key, "p/chain", 7))
            puts++;
    }
    assert(puts == 1);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);

    // A live small version over a dead large intermediate drops its chunk.
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    static char big[SF_WAL_VALUE_MAX];
    memset(big, 'a', sizeof big);
    remote_v2(&wal, 101, 1, 1, "/big", big, sizeof big);
    assert(sf_index_truncate(&index_state, &wal, "/big", 70000, NULL));
    assert(sf_index_truncate(&index_state, &wal, "/big", 100, NULL));
    uint8_t buf[128];
    size_t got = 0;
    assert(sf_index_read(&index_state, "/big", 0, buf, sizeof buf, &got) ==
               SF_INDEX_READ_OK &&
           got == 100 && buf[0] == 'a' && buf[99] == 'a');
    assert(sf_index_reclaim(&index_state, &wal, tmp));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/big", &size) && size == 100);
    got = 0;
    assert(sf_index_read(&index_state, "/big", 0, buf, sizeof buf, &got) ==
               SF_INDEX_READ_OK &&
           got == 100 && buf[0] == 'a' && buf[99] == 'a');
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Saturated timestamps that format the same still need distinct conflict names.
static void test_conflict_saturated_mtime(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t t1 = UINT64_C(253402300800), t2 = t1 + 3600;
    remote_v3(&wal, 101, 1, 1, "/sat", "a", 1, t1, false, NULL);
    remote_v3(&wal, 101, 2, 2, "/sat", "b", 1, t2, false, NULL);
    remote_v3(&wal, 101, 3, 3, "/sat", "c", 1, t1, false, NULL);
    expect_value("/sat", "c");
    expect_value("/sat.sync-conflict-99991231-235959-00000065-1", "a");
    expect_value("/sat.sync-conflict-99991231-235959-00000065-2", "b");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Renaming one conflict head over another from the same original path must
// delete the target head even when both share oseq.
static void test_conflict_rename_oseq(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    remote_v3(&wal, 101, 1, 1, "/r.txt", "A", 1, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, "/r.txt", "B", 1, 1000000000, false, NULL);
    remote_v3(&wal, 303, 1, 3, "/r.txt", "C", 1, 1000000000, false, NULL);
    const char *src = "/r.sync-conflict-20010909-014640-00000065.txt";
    const char *tgt = "/r.sync-conflict-20010909-014640-000000ca.txt";
    expect_value("/r.txt", "C");
    expect_value(src, "A");
    expect_value(tgt, "B");
    assert(sf_index_rename(&index_state, &wal, src, tgt, NULL, NULL));
    expect_value(tgt, "A");
    expect_value("/r.txt", "C");
    assert(sf_index_remove(&index_state, &wal, tgt, NULL));
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, tgt, &is_dir));
    expect_value("/r.txt", "C");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// A deep parent without room for the suffix still reports the conflict.
static void test_conflict_deep_suffix(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    char deep[SF_WAL_KEY_MAX], expected[SF_WAL_KEY_MAX + 2];
    size_t plen = 0;
    deep[plen++] = '/';
    for (int c = 0; c < 5; c++) {
        if (c)
            deep[plen++] = '/';
        memset(deep + plen, 'd', 198);
        plen += 198;
    }
    deep[plen++] = '/';
    memcpy(deep + plen, "file", 4);
    plen += 4;
    deep[plen] = 0;
    assert(plen == 1000);
    remote_v3(&wal, 101, 1, 1, deep, "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, deep, "two", 3, 1000000000, false, NULL);
    snprintf(expected, sizeof expected, "%s.", deep);
    ConflictList list;
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list));
    assert(list.count == 1 && !strcmp(list.orig[0], deep) &&
           !strcmp(list.full[0], expected));
    expect_value(deep, "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// One million entries: heap growth, replay, delete churn and slot reuse.
static void test_million_churn(void)
{
    enum { N = 1048576 }; // power of two: fills the slot table exactly
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    uint8_t key[32];
    char name[16];
    assert(sf_wal_open(&wal, tmp, true, true));
    for (unsigned i = 0; i < N; i++) {
        snprintf(name, sizeof name, "/k%06u", i);
        assert(sf_wal_append(&wal, SF_WAL_PUT, key, path_key(key, name), "v",
                             1, NULL));
    }
    uint64_t key_cap = 256;
    while (key_cap < (uint64_t)N * 9)
        key_cap *= 2;
    uint64_t dot_cap = 8;
    while (dot_cap < (uint64_t)2 * N + 1)
        dot_cap *= 2;
    uint64_t cap = (uint64_t)N * sizeof(SfIndexSlot) +
                   (uint64_t)(2 * N) * sizeof(uint32_t) + key_cap +
                   (uint64_t)N * 2 * sizeof(SfHead) +
                   dot_cap * sizeof(uint64_t);
    sf_index_init_mem(&index_state, cap);
    assert(sf_index_load(&index_state, &wal) && index_state.entry_count == N);
    for (unsigned i = 0; i < N; i++) {
        snprintf(name, sizeof name, "/k%06u", i);
        assert(sf_wal_append(&wal, SF_WAL_DELETE, key, path_key(key, name),
                             NULL, 0, NULL));
    }
    assert(sf_wal_append(&wal, SF_WAL_PUT, key, path_key(key, "/z"), "z", 1,
                         NULL));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.entry_count == 1);
    bool is_dir = false;
    assert(sf_index_exists(&index_state, "/z", &is_dir) && !is_dir);
    assert(!sf_index_exists(&index_state, "/k000000", &is_dir));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_sessions(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    char path[32], val[32];
    for (unsigned i = 0; i <= SF_SESSIONS; i++) {
        snprintf(path, sizeof path, "/s%u", i);
        snprintf(val, sizeof val, "v%u", i);
        assert(sf_index_stage_write(&index_state, &wal, path, 0, val,
                                    strlen(val)));
    }
    assert(sf_index_session_count(&index_state) == SF_SESSIONS);
    assert(!sf_index_session_dirty(&index_state, "/s0")); // LRU committed
    assert(sf_index_session_dirty(&index_state, "/s1"));
    expect_value("/s0", "v0");
    assert(sf_index_sessions_commit_all(&index_state, &wal));
    assert(sf_index_session_count(&index_state) == 0);
    expect_value("/s1", "v1");
    expect_value("/s64", "v64");

    // An idle session commits on tick after 30 s.
    uint64_t now = sf_index_now_ms();
    assert(sf_index_stage_write(&index_state, &wal, "/idle", 0, "idle", 4));
    assert(sf_index_session_dirty(&index_state, "/idle"));
    assert(sf_index_sessions_tick(&index_state, &wal,
                                  now + SF_SESSION_IDLE_MS - 1));
    assert(sf_index_session_dirty(&index_state, "/idle"));
    assert(sf_index_sessions_tick(&index_state, &wal,
                                  now + SF_SESSION_IDLE_MS + 1000));
    assert(!sf_index_session_dirty(&index_state, "/idle"));
    expect_value("/idle", "idle");

    // A namespace operation commits the session first.
    assert(sf_index_write(&index_state, &wal, "/r", 0, "abc", 3, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/r", 1, "X", 1));
    assert(sf_index_session_dirty(&index_state, "/r"));
    assert(sf_index_rename(&index_state, &wal, "/r", "/r2", NULL, NULL));
    assert(!sf_index_session_dirty(&index_state, "/r"));
    expect_value("/r2", "aXc");
    assert(sf_index_stage_truncate(&index_state, &wal, "/r2", 2));
    assert(sf_index_session_commit(&index_state, &wal, "/r2"));
    expect_value("/r2", "aX");
    // A multi-write session makes one durable flush at commit, not one per write.
    uint64_t syncs = wal.sync_count;
    for (unsigned i = 0; i < 15; i++) {
        char chunk[8];
        memcpy(chunk, "abcdefgh", 8);
        assert(sf_index_stage_write(&index_state, &wal, "/flush",
                                    (uint64_t)i * 8, chunk, 8));
    }
    assert(wal.sync_count == syncs);
    assert(sf_index_session_commit(&index_state, &wal, "/flush"));
    assert(wal.sync_count == syncs + 1);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_stage_failure_discards(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/old", 0, "keep", 4, NULL));
    assert(sf_index_write(&index_state, &wal, "/tr", 0, "keep", 4, NULL));
    static uint8_t big[SF_INLINE_MAX + SF_CHUNK_SIZE];
    memset(big, 'x', sizeof big);
    for (int op = 0; op < 3; op++) {
        sf_index_set_alloc_fail(&index_state, 0);
        bool ok;
        if (op == 0)
            ok = sf_index_stage_write(&index_state, &wal, "/new", 0, big,
                                      sizeof big);
        else if (op == 1)
            ok = sf_index_stage_write(&index_state, &wal, "/old", 0, big,
                                      sizeof big);
        else
            ok = sf_index_stage_truncate(&index_state, &wal, "/tr",
                                         UINT64_C(1) << 40);
        sf_index_set_alloc_fail(&index_state, -1);
        assert(!ok);
        assert(sf_index_session_count(&index_state) == 0);
    }
    uint64_t now = sf_index_now_ms();
    assert(sf_index_sessions_tick(&index_state, &wal,
                                  now + SF_SESSION_IDLE_MS + 1000));
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, "/new", &is_dir));
    expect_value("/old", "keep");
    expect_value("/tr", "keep");
    assert(sf_index_session_count(&index_state) == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Long extensions and deep parents stay visible in the conflict name space;
// two long names that truncate together get distinct dotted names.
static void test_conflict_name_edges(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    char base[256], path[SF_WAL_KEY_MAX];
    base[0] = 's';
    base[1] = '.';
    memset(base + 2, 'e', 252);
    base[254] = 0;
    snprintf(path, sizeof path, "/%s", base);
    remote_v3(&wal, 101, 1, 1, path, "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, path, "two", 3, 1000000000, false, NULL);
    ConflictList list;
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list));
    assert(list.count == 1 && strlen(list.full[0]) - 1 <= 255);
    expect_value(list.full[0], "one");
    expect_value(path, "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));

    // Parent of 880 bytes leaves room for a shortened conflict basename.
    char parent[900];
    size_t plen = 0;
    parent[plen++] = '/';
    for (unsigned c = 0; c < 4; c++) {
        if (c)
            parent[plen++] = '/';
        memset(parent + plen, 'd', 200);
        plen += 200;
    }
    parent[plen++] = '/';
    memset(parent + plen, 'p', 75);
    plen += 75;
    parent[plen] = 0;
    assert(plen == 880);
    char base2[140];
    memset(base2, 'b', 120);
    memcpy(base2 + 120, ".txt", 4);
    base2[124] = 0;
    char deep[SF_WAL_KEY_MAX];
    memcpy(deep, parent, plen);
    deep[plen] = '/';
    memcpy(deep + plen + 1, base2, 125);
    assert(strlen(deep) == 1005);
    remote_v3(&wal, 101, 1, 1, deep, "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, deep, "two", 3, 1000000000, false, NULL);
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list));
    assert(list.count == 1 && strlen(list.full[0]) <= 1023);
    expect_value(list.full[0], "one");
    expect_value(deep, "two");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    fresh(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));

    // Different long basenames with the same truncated stem and extension.
    char long1[300], long2[300];
    memset(long1, 'x', 250);
    memcpy(long1 + 250, "A.txt", 6);
    memset(long2, 'x', 250);
    memcpy(long2 + 250, "B.txt", 6);
    path[0] = '/';
    path[1] = 'c';
    path[2] = '/';
    memcpy(path + 3, long1, 255);
    path[258] = 0;
    char path2[260];
    path2[0] = '/';
    path2[1] = 'c';
    path2[2] = '/';
    memcpy(path2 + 3, long2, 255);
    path2[258] = 0;
    remote_v3(&wal, 101, 1, 1, path, "one1", 4, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, path, "two1", 4, 1000000000, false, NULL);
    remote_v3(&wal, 101, 2, 3, path2, "one2", 4, 1000000000, false, NULL);
    remote_v3(&wal, 202, 2, 4, path2, "two2", 4, 1000000000, false, NULL);
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list));
    assert(list.count == 2 && strcmp(list.full[0], list.full[1]));
    for (unsigned i = 0; i < 2; i++) {
        if (!strcmp(list.orig[i], path))
            expect_value(list.full[i], "one1");
        else
            expect_value(list.full[i], "one2");
    }
    SfIndexEntry entries[8];
    size_t count = 0;
    assert(sf_index_list(&index_state, "/c", entries, 8, &count) &&
           count == 4);
    expect_value(path, "two1");
    expect_value(path2, "two2");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// A file as large as one record can hold, v3 inline or v2, grows into chunks
// with all its bytes, also when SF_WAL_VALUE_MAX is more than one chunk.
static void test_grow_largest_record(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    sf_index_init(&index_state);
    assert(sf_index_load(&index_state, &wal));
    static uint8_t value[SF_WAL_VALUE_MAX], got_value[SF_WAL_VALUE_MAX];
    for (size_t i = 0; i < sizeof value; i++)
        value[i] = (uint8_t)(i % 251 + 1);
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = path_key(key, "/v2"), got = 0;
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, key, key_len, value,
                           SF_WAL_VALUE_MAX, NULL));
    assert(sf_index_write(&index_state, &wal, "/v3", 0, value, SF_INLINE_MAX,
                          NULL));
    static const char *const names[2] = {"/v2", "/v3"};
    static const size_t sizes[2] = {SF_WAL_VALUE_MAX, SF_INLINE_MAX};
    for (unsigned i = 0; i < 2; i++) {
        assert(sf_index_truncate(&index_state, &wal, names[i],
                                 2 * (uint64_t)SF_WAL_VALUE_MAX, NULL));
        assert(sf_index_read(&index_state, names[i], 0, got_value, sizes[i],
                             &got) == 0 &&
               got == sizes[i] && !memcmp(value, got_value, got));
        assert(sf_index_read(&index_state, names[i], sizes[i], got_value,
                             SF_WAL_VALUE_MAX, &got) == 0 &&
               got == SF_WAL_VALUE_MAX);
        for (size_t k = 0; k < got; k++)
            assert(!got_value[k]);
    }
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Legacy v2 values just over the inline limit move as one chunk and a
// depth-1 commit.
static void test_rename_legacy_large(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    static uint8_t value[SF_WAL_VALUE_MAX];
    static const size_t sizes[2] = {SF_INLINE_MAX + 1, SF_WAL_VALUE_MAX};
    char oldpaths[2][16], newpaths[2][16];
    for (unsigned i = 0; i < 2; i++) {
        snprintf(oldpaths[i], sizeof oldpaths[i], "/old%u", i);
        snprintf(newpaths[i], sizeof newpaths[i], "/new%u", i);
        memset(value, (int)('a' + i), sizes[i]);
        uint8_t key[SF_WAL_KEY_MAX];
        size_t key_len = path_key(key, oldpaths[i]);
        uint64_t seq = 0;
        assert(sf_wal_append(&wal, SF_WAL_PUT, key, key_len, value, sizes[i],
                             &seq));
    }
    assert(sf_index_load(&index_state, &wal));
    for (unsigned i = 0; i < 2; i++)
        assert(sf_index_rename(&index_state, &wal, oldpaths[i], newpaths[i],
                               NULL, NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    bool is_dir = false;
    for (unsigned i = 0; i < 2; i++) {
        assert(!sf_index_exists(&index_state, oldpaths[i], &is_dir));
        const uint8_t *v = NULL;
        size_t vl = 0;
        assert(sf_index_lookup(&index_state, newpaths[i], &v, &vl) &&
               vl == sizes[i]);
        for (size_t at = 0; at < vl; at += 4096)
            assert(v[at] == (uint8_t)('a' + i));
        assert(v[vl - 1] == (uint8_t)('a' + i));
    }
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Sparse dirty pages are charged against the memory cap instead of growing
// without bound.
static void test_memory_cap_sessions(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    sf_index_init_mem(&index_state, UINT64_C(1024) * 1024);
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/sparse", SF_FILE_MAX - 1, "z",
                          1, NULL));
    bool failed = false;
    uint64_t stride = UINT64_C(1024) * SF_CHUNK_SIZE;
    for (unsigned p = 0; p < 512; p++) {
        if (!sf_index_stage_write(&index_state, &wal, "/sparse",
                                  (uint64_t)p * stride, "x", 1)) {
            failed = true;
            break;
        }
    }
    assert(failed);
    assert(index_state.mem_used <= index_state.mem_cap);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);

    // Directory scratch is charged too: no list buffer beyond the cap.
    fresh(tmp);
    assert(sf_wal_open(&wal, tmp, true, true));
    sf_index_init(&index_state);
    assert(sf_index_load(&index_state, &wal));
    char path[32];
    uint8_t key[SF_WAL_KEY_MAX];
    for (unsigned i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/d/f%u", i);
        size_t key_len = path_key(key, path);
        assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, key, key_len,
                               (const uint8_t *)"v", 1, NULL));
    }
    index_state.mem_cap =
        index_state.mem_used + 16 * sizeof(SfIndexEntry);
    SfIndexEntry entries[128];
    size_t count = 0;
    assert(!sf_index_list(&index_state, "/d", entries, 128, &count));
    assert(index_state.mem_used <= index_state.mem_cap);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

#if SIZE_MAX <= UINT32_MAX
// On 32-bit an oversized explicit cap must not wrap an allocation product.
static void test_32bit_cap_overflow(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init_mem(&index_state, UINT64_MAX);
    index_state.self = 1;
    index_state.origin_count = 1;
    index_state.origins[0] = 1;
    index_state.vv[0] = (uint64_t)(UINT32_MAX / sizeof(uint64_t));
    index_state.dots[0] = NULL;
    index_state.dot_cap[0] = 0;
    index_state.gc_candidate = UINT64_MAX;
    assert(sf_wal_open(&wal, tmp, true, true));
    uint64_t tip = wal.next_seq;
    uint8_t key[8];
    size_t key_len = path_key(key, "/a");
    assert(!sf_index_commit(&index_state, &wal, SF_WAL_PUT, key, key_len,
                            (const uint8_t *)"v", 1, NULL));
    assert(wal.next_seq == tip);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}
#endif

// Reservation fails before the WAL append; a post-append rollback keeps the
// staged sessions of unrelated paths.
static void test_reserve_preserves_sessions(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/base", 0, "v", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/held", 0, "staged",
                                6));
    uint64_t tip = wal.next_seq;
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_write(&index_state, &wal, "/other", 0, "x", 1, NULL));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(wal.next_seq == tip);
    assert(sf_index_session_dirty(&index_state, "/held"));
    expect_value("/held", "staged");
    index_state.last_seq = UINT64_MAX - 1;
    static const uint8_t key[] = "p/roll";
    assert(!sf_index_commit(&index_state, &wal, SF_WAL_PUT, key,
                            sizeof key - 1, (const uint8_t *)"x", 1, NULL));
    assert(wal.next_seq == tip);
    assert(sf_index_session_dirty(&index_state, "/held"));
    expect_value("/held", "staged");
    assert(sf_index_session_commit(&index_state, &wal, "/held"));
    expect_value("/held", "staged");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Compaction and reclaim refuse to run while a session holds staged data.
static void test_compact_sessions(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/base", 0, "a", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/open", 0, "b", 1));
    uint64_t tip = wal.next_seq, syncs = wal.sync_count;
    assert(!sf_index_compact(&index_state, &wal, tmp));
    assert(!sf_index_reclaim(&index_state, &wal, tmp));
    assert(wal.next_seq == tip && wal.sync_count == syncs);
    assert(sf_index_session_dirty(&index_state, "/open"));
    assert(sf_index_session_commit(&index_state, &wal, "/open"));
    assert(sf_index_compact(&index_state, &wal, tmp));
    expect_value("/open", "b");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Power-loss cut at every record boundary and inside each record of a script
// of multi-write sessions: the visible state is the last committed state.
static void test_session_powerloss(void)
{
    enum { FILES = 4, MAX_REC = 128, MAX_LEN = 64 };
    char master[32], cut_path[32];
    fresh(master);
    fresh(cut_path);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, master, true, true) &&
           sf_index_load(&index_state, &wal));
    static uint8_t cur[FILES][MAX_LEN];
    static size_t cur_len[FILES];

    for (unsigned step = 0; step < 20; step++) {
        unsigned file = step % FILES;
        char path[16];
        snprintf(path, sizeof path, "/p%u", file);
        uint8_t bytes[16];
        size_t n = 1 + (step * 7) % 12;
        for (size_t i = 0; i < n; i++)
            bytes[i] = (uint8_t)('a' + (step + i) % 26);
        uint64_t off = (step * 5) % 40;
        assert(sf_index_stage_write(&index_state, &wal, path, off, bytes, n));
        size_t end = (size_t)off + n;
        if (end > cur_len[file]) {
            memset(cur[file] + cur_len[file], 0, end - cur_len[file]);
            cur_len[file] = end;
        }
        memcpy(cur[file] + off, bytes, n);
        uint64_t trunc = (step % 5 == 4) ? (step % 19) : cur_len[file];
        if (step % 5 == 4) {
            assert(sf_index_stage_truncate(&index_state, &wal, path,
                                           trunc));
            cur_len[file] = (size_t)trunc;
        }
        assert(sf_index_session_commit(&index_state, &wal, path));
    }
    assert(sf_wal_close(&wal));
    // Read the master records and build the expected state per boundary.
    static uint8_t state[MAX_REC + 1][FILES][MAX_LEN];
    static size_t state_len[MAX_REC + 1][FILES];
    static bool state_present[MAX_REC + 1][FILES];
    static uint64_t bound[MAX_REC + 1];
    unsigned records = 0;
    {
        SfWal src;
        assert(sf_wal_open(&src, master, false, false));
        records = (unsigned)(src.next_seq - 1);
        assert(records <= MAX_REC);
        uint64_t off = 0;
        bound[0] = 0;
        memset(state[0], 0, sizeof state[0]);
        memset(state_len[0], 0, sizeof state_len[0]);
        memset(state_present[0], 0, sizeof state_present[0]);
        for (unsigned r = 1; r <= records; r++) {
            static uint8_t rec[SF_WAL_RECORD_MAX];
            size_t len = 0;
            assert(sf_wal_read(&src, r, rec, sizeof rec, &len));
            unsigned op = 0;
            const uint8_t *key = NULL, *val = NULL;
            size_t kl = 0, vl = 0;
            assert(sf_wal_parse_record(rec, len, &op, NULL, &key, &kl, &val,
                                       &vl));
            memcpy(state[r], state[r - 1], sizeof state[r]);
            memcpy(state_len[r], state_len[r - 1], sizeof state_len[r]);
            memcpy(state_present[r], state_present[r - 1],
                   sizeof state_present[r]);
            if (op == SF_WAL_PUT && kl == 4 && key[0] == 'p' &&
                key[1] == '/' && key[2] == 'p' && key[3] >= '0' &&
                key[3] < '0' + FILES) {
                unsigned f = (unsigned)(key[3] - '0');
                const uint8_t *body = val;
                size_t n = vl;
                if (rec[4] == 3) {
                    assert(vl >= SF_VERSION_HEAD);
                    uint64_t sz = (uint64_t)val[0] << 56 |
                                  (uint64_t)val[1] << 48 |
                                  (uint64_t)val[2] << 40 |
                                  (uint64_t)val[3] << 32 |
                                  (uint64_t)val[4] << 24 |
                                  (uint64_t)val[5] << 16 |
                                  (uint64_t)val[6] << 8 | val[7];
                    size_t hdr = SF_VERSION_HEAD +
                                 ((val[16] & SF_VERSION_FLAG_BASE)
                                      ? SF_VERSION_BASE
                                      : 0) +
                                 ((val[16] & SF_VERSION_FLAG_LEGACY)
                                      ? SF_VERSION_LEGACY
                                      : 0) +
                                 ((val[16] & SF_VERSION_FLAG_GENERATION)
                                      ? SF_VERSION_GENERATION
                                      : 0);
                    assert(!(val[16] & SF_VERSION_FLAG_RENAME));
                    assert(val[17] == 0 && hdr + sz == vl);
                    body = val + hdr;
                    n = (size_t)sz;
                }
                assert(n <= MAX_LEN);
                memcpy(state[r][f], body, n);
                state_len[r][f] = n;
                state_present[r][f] = true;
            }
            off += (uint64_t)(rec[4] == 1 ? SF_WAL_HEADER : SF_WAL_HEADER_V2) +
                   kl + vl;
            bound[r] = off;
        }
        assert(sf_wal_close(&src));
    }
    static uint8_t all[1024 * 1024];
    size_t master_size = 0;
    {
        int fd = open(master, O_RDONLY);
        assert(fd >= 0);
        ssize_t got = read(fd, all, sizeof all);
        assert(got >= 0);
        master_size = (size_t)got;
        close(fd);
    }
    assert(master_size == bound[records]);
    SfIndex check;
    static char cut[32];
    for (int mid = 0; mid < 2; mid++) {
        for (unsigned r = 0; r <= records; r++) {
            uint64_t at = mid && r ? bound[r - 1] + (bound[r] - bound[r - 1]) / 2
                                   : bound[r];
            if (mid && !r)
                continue;
            if (at == 0)
                continue;
            strcpy(cut, cut_path);
            int fd = open(cut, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            assert(fd >= 0 && write(fd, all, (size_t)at) == (ssize_t)at &&
                   close(fd) == 0);
            SfWal w;
            assert(sf_wal_open(&w, cut, false, true));
            sf_index_init_mem(&check, 0);
            assert(sf_index_load(&check, &w));
            unsigned snap = mid ? r - 1 : r;
            for (unsigned f = 0; f < FILES; f++) {
                char path[16];
                snprintf(path, sizeof path, "/p%u", f);
                const uint8_t *v = NULL;
                size_t vl = 0;
                bool have = sf_index_lookup(&check, path, &v, &vl);
                if (!state_present[snap][f]) {
                    assert(!have);
                    continue;
                }
                assert(have && vl == state_len[snap][f] &&
                       (vl == 0 || !memcmp(v, state[snap][f], vl)));
            }
            assert(sf_wal_close(&w));
            assert(unlink(cut) == 0);
        }
    }
    assert(unlink(master) == 0);
    sf_index_free(&check);
    sf_index_init(&index_state);
}

static void test_fs_ops(const char *tmp)
{
    SfWal wal;
    bool is_dir = false, busy = false;
    SfIndexEntry entries[8];
    size_t count = 0;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_create(&index_state, &wal, "/d", true, NULL));
    assert(sf_index_exists(&index_state, "/d", &is_dir) && is_dir);
    assert(!sf_index_create(&index_state, &wal, "/d", false, NULL));
    assert(!sf_index_create(&index_state, &wal, "/", true, NULL));
    assert(sf_index_list(&index_state, "/", entries, 8, &count) &&
           count == 1 && child_is(&entries[0], "d", SF_INDEX_DIR));
    assert(sf_index_create(&index_state, &wal, "/d/f", false, NULL));
    assert(sf_index_write(&index_state, &wal, "/d/f", 0, "data", 4, NULL));
    // Non-empty directories refuse remove and rename.
    assert(!sf_index_remove(&index_state, &wal, "/d", NULL));
    assert(!sf_index_rename(&index_state, &wal, "/d", "/e", &busy, NULL) &&
           busy);
    assert(sf_index_rename(&index_state, &wal, "/d/f", "/g", &busy, NULL));
    expect_value("/g", "data");
    assert(!sf_index_exists(&index_state, "/d/f", &is_dir));
    assert(sf_index_rename(&index_state, &wal, "/d", "/e", &busy, NULL));
    assert(sf_index_exists(&index_state, "/e", &is_dir) && is_dir);
    assert(!sf_index_rename(&index_state, &wal, "/g", "/e", NULL, NULL));
    assert(!sf_index_rename(&index_state, &wal, "/e", "/e/x", NULL, NULL));
    assert(sf_index_create(&index_state, &wal, "/h", false, NULL));
    assert(sf_index_rename(&index_state, &wal, "/g", "/h", NULL, NULL));
    expect_value("/h", "data");

    // Tags and edges follow a rename and go away with an unlink.
    static const uint8_t tag_key[] = "t/h\0blue", edge_out[] = "e/h\0/e";
    static const uint8_t edge_in[] = "e/e\0/h", loop[] = "e/h\0/h";
    const uint8_t *keys[4] = {tag_key, edge_out, edge_in, loop};
    size_t lens[4] = {sizeof tag_key - 1, sizeof edge_out - 1,
                      sizeof edge_in - 1, sizeof loop - 1};
    for (unsigned i = 0; i < 4; i++)
        assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, keys[i],
                               lens[i], NULL, 0, NULL));
    assert(sf_index_rename(&index_state, &wal, "/h", "/k", NULL, NULL));
    SfIndexRef refs[4];
    assert(sf_index_tags(&index_state, "/k", refs, 4, &count) && count == 1 &&
           key_is(&refs[0], "blue"));
    assert(sf_index_tags(&index_state, "/h", refs, 4, &count) && count == 0);
    assert(sf_index_edges(&index_state, "/k", refs, 4, &count) && count == 2);
    assert(sf_index_backlinks(&index_state, "/k", refs, 4, &count) &&
           count == 2); // from /e and the self-loop
    assert(sf_index_edges(&index_state, "/h", refs, 4, &count) && count == 0);
    assert(sf_index_rename(&index_state, &wal, "/k", "/h", NULL, NULL));
    // A rename whose moved keys would exceed SF_WAL_KEY_MAX is refused whole.
    char long_path[SF_WAL_KEY_MAX - 4];
    memset(long_path, 'x', sizeof long_path - 1);
    long_path[0] = '/';
    long_path[sizeof long_path - 1] = 0;
    assert(!sf_index_rename(&index_state, &wal, "/h", long_path, NULL, NULL));
    expect_value("/h", "data");
    assert(sf_index_remove(&index_state, &wal, "/e", NULL));
    assert(!sf_index_remove(&index_state, &wal, "/e", NULL));
    // Removing /e dropped the edges naming it; removing /h drops the rest.
    assert(sf_index_backlinks(&index_state, "/h", refs, 4, &count) &&
           count == 1); // only the self-loop remains
    assert(sf_index_remove(&index_state, &wal, "/h", NULL));
    assert(sf_index_tags(&index_state, "/h", refs, 4, &count) && count == 0);
    assert(sf_index_edges(&index_state, "/h", refs, 4, &count) && count == 0);
    assert(sf_index_backlinks(&index_state, "/h", refs, 4, &count) &&
           count == 0);
    assert(sf_index_write(&index_state, &wal, "/h", 0, "data", 4, NULL));
    // Create/remove churn past the initial heap capacities.
    char name[32];
    for (unsigned i = 0; i < 100; i++) {
        snprintf(name, sizeof name, "/tmp%u", i);
        assert(sf_index_create(&index_state, &wal, name, false, NULL));
        assert(sf_index_remove(&index_state, &wal, name, NULL));
    }
    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index_state, &wal));
    expect_value("/h", "data");
    assert(sf_index_list(&index_state, "/", entries, 8, &count) &&
           count == 1 && child_is(&entries[0], "h", SF_INDEX_FILE));
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);
}

static void fresh(char *path)
{
    strcpy(path, "/tmp/semfs-indexb-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

enum { CV_KEYS = 24 };
static uint32_t cv_len[CV_KEYS], cv_gen[CV_KEYS];

static uint8_t cv_byte(unsigned key, uint32_t gen, size_t at)
{
    return (uint8_t)(key * 7 + gen * 31 + at * 13 + (at >> 8));
}

static void cv_check(void)
{
    for (unsigned k = 0; k < CV_KEYS; k++) {
        char path[16];
        snprintf(path, sizeof path, "/c%u", k);
        const uint8_t *value = NULL;
        size_t len = 0;
        assert(sf_index_lookup(&index_state, path, &value, &len) &&
               len == cv_len[k]);
        for (size_t at = 0; at < len; at++)
            assert(value[at] == cv_byte(k, cv_gen[k], at));
    }
}

// Overwrites of values of many sizes: values live only in the WAL now, and
// every version must survive, including across a reload.
static void test_value_compaction(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    static uint8_t value[SF_WAL_VALUE_MAX];
    uint8_t key[SF_WAL_KEY_MAX];
    uint32_t seed = 12345;
    uint64_t appended = 0;
    for (unsigned step = 0; step < CV_KEYS || appended < 13000000; step++) {
        seed = seed * 1103515245u + 12345u;
        unsigned k = step < CV_KEYS ? step : (seed >> 8) % CV_KEYS;
        uint32_t len = 20000 + (seed >> 4) % (SF_WAL_VALUE_MAX - 20000);
        char path[16];
        snprintf(path, sizeof path, "/c%u", k);
        size_t key_len = path_key(key, path);
        cv_gen[k]++;
        for (size_t at = 0; at < len; at++)
            value[at] = cv_byte(k, cv_gen[k], at);
        assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, key, key_len,
                               value, len, NULL));
        cv_len[k] = len;
        appended += len;
        if (step >= CV_KEYS - 1 && step % 16 == 0)
            cv_check();
    }
    cv_check();
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    cv_check();
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);
}

// A legacy (v1) log has no IDENT, yet its deletes set the GC watermark. The
// node still refuses an unknown writer stamped under it, still takes the
// next record of its old peer (origin 0, like its own history), and replay
// and compaction keep all of it.
static void test_watermark_without_ident(void)
{
    char tmp[32], other_path[32];
    fresh(tmp);
    fresh(other_path);
    SfWal wal, other;
    assert(sf_wal_open(&wal, tmp, true, true));
    put_path(&wal, "/a", "1", 1);
    delete_path(&wal, "/a", 2);
    assert(sf_index_load(&index_state, &wal));
    assert(!index_state.self && index_state.gc_watermark == 2);
    index_state.gc_candidate = 0; // as semfsd with peers
    assert(sf_wal_open(&other, other_path, true, true));
    put_path(&other, "/x", "x", 1);
    put_path(&other, "/x", "x", 2);
    put_path(&other, "/legacy", "L", 3); // the old peer's next record
    uint8_t key[8];
    size_t key_len = path_key(key, "/a");
    SfStamp low = {88, 1, 2}, high = {99, 1, 3};
    assert(sf_wal_append_stamped(&other, &low, SF_WAL_PUT, key, key_len, "z",
                                 1, NULL));
    assert(sf_wal_append_stamped(&other, &high, SF_WAL_PUT, key, key_len, "h",
                                 1, NULL));
    static uint8_t record[SF_WAL_RECORD_MAX];
    size_t len = 0;
    uint64_t tip = wal.next_seq;
    assert(sf_wal_read(&other, 4, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_REJECTED);
    assert(wal.next_seq == tip);
    assert(sf_wal_read(&other, 3, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(sf_wal_read(&other, 5, record, sizeof record, &len));
    assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
           SF_INDEX_REMOTE_APPLIED);
    assert(!index_state.self);
    expect_value("/legacy", "L");
    expect_value("/a", "h");
    assert(sf_wal_close(&other) && unlink(other_path) == 0);
    assert(sf_index_compact(&index_state, &wal, tmp));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index_state, &wal));
    assert(!index_state.self && index_state.gc_watermark == 2 &&
           sf_index_vv(&index_state, 0) == 3 && sf_index_vv(&index_state, 99) == 1);
    expect_value("/legacy", "L");
    expect_value("/a", "h");
    // Origin table full: a first local write or retirement would need a slot
    // for its new origin, so it is refused before even IDENT is logged.
    assert(sf_wal_open(&other, other_path, true, true));
    for (uint32_t o = 1000; index_state.origin_count < SF_INDEX_ORIGINS_MAX;
         o++) {
        SfStamp writer = {o, 1, index_state.lamport + 1};
        uint64_t seq = 0;
        assert(sf_wal_append_stamped(&other, &writer, SF_WAL_NOOP, NULL, 0,
                                     NULL, 0, &seq));
        assert(sf_wal_read(&other, seq, record, sizeof record, &len));
        assert(sf_index_commit_remote(&index_state, &wal, record, len) ==
               SF_INDEX_REMOTE_APPLIED);
    }
    tip = wal.next_seq;
    key_len = path_key(key, "/n");
    assert(!sf_index_commit(&index_state, &wal, SF_WAL_PUT, key, key_len,
                            (const uint8_t *)"n", 1, NULL));
    assert(!sf_index_retire(&index_state, &wal, 1000, NULL));
    assert(wal.next_seq == tip && !index_state.self);
    assert(sf_wal_close(&other) && unlink(other_path) == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// Malformed paths and arguments are refused by every query, never matched.
static void test_bad_paths(void)
{
    static const char *bad[] = {"", "a", "/a/", "//a", "/a//b", "/a/./b",
                                "/a/../b", "/.", "/.."};
    SfIndexEntry entries[2];
    SfIndexRef refs[2];
    const uint8_t *value = NULL;
    size_t count = 9, len = 0;
    bool is_dir = false;
    sf_index_init(&index_state);
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        assert(!sf_index_lookup(&index_state, bad[i], &value, &len));
        assert(!sf_index_exists(&index_state, bad[i], &is_dir));
        assert(!sf_index_list(&index_state, bad[i], entries, 2, &count) &&
               count == 0);
        count = 9;
        assert(!sf_index_tags(&index_state, bad[i], refs, 2, &count) &&
               count == 0);
        count = 9;
        assert(!sf_index_edges(&index_state, bad[i], refs, 2, &count) &&
               count == 0);
    }
    static char long_path[SF_WAL_KEY_MAX + 1];
    memset(long_path, 'x', SF_WAL_KEY_MAX);
    long_path[0] = '/'; // 1024 bytes: key 'p' + path is one over the limit
    assert(!sf_index_lookup(&index_state, long_path, &value, &len));
    assert(!sf_index_exists(&index_state, long_path, &is_dir));
    // A NUL inside a raw key's path, or an empty key, is not a valid key.
    static const uint8_t nul_key[] = "p/a\0b";
    assert(!sf_index_can_apply(&index_state, SF_WAL_PUT, nul_key,
                               sizeof nul_key - 1, 0));
    assert(!sf_index_can_apply(&index_state, SF_WAL_PUT, NULL, 0, 0));
    assert(!sf_index_lookup(NULL, "/a", &value, &len) &&
           !sf_index_lookup(&index_state, NULL, &value, &len) &&
           !sf_index_exists(&index_state, "/a", NULL) &&
           !sf_index_list(&index_state, "/", NULL, 0, &count) &&
           !sf_index_tags(&index_state, "/a", refs, 2, NULL) &&
           !sf_index_backlinks(NULL, "/a", refs, 2, &count) &&
           !sf_index_load(NULL, NULL) && !sf_index_ensure_self(NULL, NULL));
    sf_index_init(NULL);
    assert(sf_index_vv(NULL, 1) == 0 && !sf_index_retired(NULL, 1, NULL));
}

// Limits at exactly their edge: the largest key and value fit, one more
// byte does not, and lists report a full caller buffer instead of cutting.
static void test_edges_of_limits(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    static char path[SF_WAL_KEY_MAX + 1];
    memset(path, 'x', SF_WAL_KEY_MAX);
    path[0] = '/';
    path[SF_WAL_KEY_MAX - 1] = 0; // 1023 bytes + 'p' = SF_WAL_KEY_MAX
    assert(sf_index_write(&index_state, &wal, path, 0, "v", 1, NULL));
    path[SF_WAL_KEY_MAX - 1] = 'x';
    assert(!sf_index_write(&index_state, &wal, path, 0, "v", 1, NULL));
    assert(!sf_index_write(&index_state, &wal, "", 0, "v", 1, NULL));
    static uint8_t big[SF_INLINE_MAX];
    memset(big, 'b', sizeof big);
    assert(sf_index_write(&index_state, &wal, "/max", 0, big, sizeof big,
                          NULL));
    // A write past the inline size uses the chunk tree.
    assert(sf_index_write(&index_state, &wal, "/max", 1, big, sizeof big,
                          NULL));
    // Sparse writes up to SF_FILE_MAX work; past it is refused.
    assert(sf_index_write(&index_state, &wal, "/max", SF_FILE_MAX - 1, "z", 1,
                          NULL));
    assert(!sf_index_write(&index_state, &wal, "/max", SF_FILE_MAX, "x", 1,
                           NULL));
    assert(!sf_index_write(&index_state, &wal, "/max", SF_FILE_MAX + 1, NULL,
                           0, NULL));
    assert(!sf_index_truncate(&index_state, &wal, "/max", SF_FILE_MAX + 1,
                              NULL));
    assert(sf_index_truncate(&index_state, &wal, "/max", 2, NULL));
    expect_value("/max", "bb");

    static const uint8_t tags[2][8] = {"t/max\0a", "t/max\0b"};
    static const uint8_t edges[2][10] = {"e/max\0/x1", "e/max\0/x2"};
    for (unsigned i = 0; i < 2; i++) {
        assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, tags[i], 7,
                               NULL, 0, NULL));
        assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, edges[i], 9,
                               NULL, 0, NULL));
    }
    SfIndexEntry entries[2];
    SfIndexRef refs[2];
    size_t count = 0;
    assert(!sf_index_list(&index_state, "/", entries, 1, &count) &&
           count == 1);
    assert(sf_index_list(&index_state, "/", entries, 2, &count) && count == 2);
    assert(!sf_index_tags(&index_state, "/max", refs, 1, &count) &&
           count == 1);
    assert(!sf_index_edges(&index_state, "/max", refs, 1, &count) &&
           count == 1);
    assert(sf_index_backlinks(&index_state, "/x1", refs, 1, &count) &&
           count == 1 && key_is(&refs[0], "/max"));
    assert(!sf_index_backlinks(&index_state, "/x1", refs, 0, &count) &&
           count == 0);
    // The longest valid path is a valid edge query too (it just has none).
    path[SF_WAL_KEY_MAX - 1] = 0;
    count = 9;
    assert(sf_index_edges(&index_state, path, refs, 2, &count) && count == 0);
    // Missing output or count alone is refused, even when edges match.
    assert(!sf_index_edges(&index_state, "/max", NULL, 2, &count));
    assert(!sf_index_edges(&index_state, "/max", refs, 2, NULL));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// A directory with any child stays: a child in the first slot, or only a
// subdirectory. A rename whose moved tag key is exactly SF_WAL_KEY_MAX fits.
static void test_dir_children(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/d/f", 0, "x", 1, NULL));
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT,
                           (const uint8_t *)"d/d", 3, NULL, 0, NULL));
    assert(!sf_index_remove(&index_state, &wal, "/d", NULL));
    assert(sf_index_create(&index_state, &wal, "/e", true, NULL));
    assert(sf_index_create(&index_state, &wal, "/e/s", true, NULL));
    assert(!sf_index_remove(&index_state, &wal, "/e", NULL));

    // 't' + path + NUL + 1-byte tag: path of SF_WAL_KEY_MAX - 3 bytes.
    static char to[SF_WAL_KEY_MAX];
    memset(to, 'n', SF_WAL_KEY_MAX - 3);
    to[0] = '/';
    to[SF_WAL_KEY_MAX - 3] = 0;
    assert(sf_index_write(&index_state, &wal, "/a", 0, "v", 1, NULL));
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT,
                           (const uint8_t *)"t/a\0t", 5, NULL, 0, NULL));
    assert(sf_index_rename(&index_state, &wal, "/a", to, NULL, NULL));
    SfIndexRef refs[2];
    size_t count = 0;
    assert(sf_index_tags(&index_state, to, refs, 2, &count) && count == 1);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// The stamp of a path is its newest write, at it or below it; a bad path
// has none.
static void test_stamp(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/s", 0, "1", 1, NULL));
    uint64_t s = index_state.lamport;
    assert(sf_index_write(&index_state, &wal, "/t", 0, "2", 1, NULL));
    assert(sf_index_write(&index_state, &wal, "/d/f", 0, "3", 1, NULL));
    uint64_t d = index_state.lamport;
    assert(s && d > s);
    assert(sf_index_stamp(&index_state, "/s") == s);
    assert(sf_index_stamp(&index_state, "/d") == d);
    assert(sf_index_stamp(&index_state, "/") == d);
    assert(sf_index_stamp(&index_state, "") == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// Same FNV-1a as index.c: finds keys whose probe chain wraps the table end.
// The empty index grows to 8 slots and a 16-bucket hash on its first write,
// and five keys keep it there.
enum { TEST_HASH_SLOTS = 16 };
static uint32_t bucket_of(const char *path)
{
    uint32_t h = UINT32_C(2166136261);
    h = (h ^ 'p') * UINT32_C(16777619);
    for (const char *p = path; *p; p++)
        h = (h ^ (uint8_t)*p) * UINT32_C(16777619);
    return h % TEST_HASH_SLOTS;
}

static void test_hash_wrap(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    char names[3][16];
    unsigned found = 0;
    for (unsigned i = 0; found < 3; i++) {
        snprintf(names[found], sizeof names[0], "/w%u", i);
        if (bucket_of(names[found]) == TEST_HASH_SLOTS - 1)
            found++;
    }
    for (unsigned i = 0; i < 3; i++)
        assert(sf_index_write(&index_state, &wal, names[i], 0, names[i] + 1,
                              strlen(names[i] + 1), NULL));
    // The middle key's tombstone stays in the chain; the last stays reachable.
    assert(sf_index_remove(&index_state, &wal, names[1], NULL));
    for (unsigned pass = 0; pass < 2; pass++) {
        const uint8_t *value = NULL;
        size_t len = 0;
        expect_value(names[0], names[0] + 1);
        expect_value(names[2], names[2] + 1);
        assert(!sf_index_lookup(&index_state, names[1], &value, &len));
        assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
               sf_index_load(&index_state, &wal));
    }
    // A chain starting one bucket before the end steps to the last bucket.
    found = 0;
    for (unsigned i = 0; found < 2; i++) {
        snprintf(names[found], sizeof names[0], "/x%u", i);
        if (bucket_of(names[found]) == TEST_HASH_SLOTS - 2)
            found++;
    }
    for (unsigned i = 0; i < 2; i++)
        assert(sf_index_write(&index_state, &wal, names[i], 0, names[i] + 1,
                              strlen(names[i] + 1), NULL));
    expect_value(names[0], names[0] + 1);
    expect_value(names[1], names[1] + 1);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// Replay of a log under a small --index-mem cap fails as a whole and leaves
// an empty index; the live index refuses writes that need more room.
static void test_replay_over_capacity(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    uint8_t key[32];
    char name[16];
    uint64_t cap8 = (uint64_t)8 * sizeof(SfIndexSlot) +
                    (uint64_t)16 * sizeof(uint32_t) + 256 +
                    (uint64_t)16 * sizeof(SfHead) +
                    (uint64_t)8 * sizeof(uint64_t) +
                    (uint64_t)8 * sizeof(uint64_t);
    assert(sf_wal_open(&wal, tmp, true, true));
    for (unsigned i = 0; i < 9; i++) {
        snprintf(name, sizeof name, "/n%u", i);
        assert(sf_wal_append(&wal, SF_WAL_PUT, key, path_key(key, name), "",
                             0, NULL));
    }
    sf_index_init_mem(&index_state, cap8);
    assert(!sf_index_load(&index_state, &wal));
    assert(index_state.entry_count == 0 && index_state.last_seq == 0);
    assert(sf_wal_truncate(&wal, 9));
    assert(sf_index_load(&index_state, &wal) && index_state.entry_count == 8);
    assert(sf_index_ensure_self(&index_state, &wal));
    uint64_t tip = wal.next_seq;
    assert(!sf_index_write(&index_state, &wal, "/over", 0, "x", 1, NULL));
    assert(wal.next_seq == tip);
    assert(sf_index_write(&index_state, &wal, "/n0", 0, "z", 1, NULL));
    expect_value("/n0", "z");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Records replay must reject; each is cut off again before the next.
static void test_replay_rejects(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    SfStamp ident = {5, 0, 0}, other_ident = {6, 0, 0}, zero_ident = {0, 0, 0};
    assert(sf_wal_append_stamped(&wal, &ident, SF_WAL_IDENT, NULL, 0, NULL, 0,
                                 NULL));
    const uint8_t no_origin[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    SfStamp write1 = {5, 1, 1}, gap = {5, 3, 2};
    uint64_t seq = 0;
    for (unsigned c = 0; c < 4; c++) {
        bool ok = c == 0 ? sf_wal_append_stamped(&wal, &other_ident,
                                                 SF_WAL_IDENT, NULL, 0, NULL,
                                                 0, &seq)
                : c == 1 ? sf_wal_append_stamped(&wal, &zero_ident,
                                                 SF_WAL_IDENT, NULL, 0, NULL,
                                                 0, &seq)
                : c == 2 ? sf_wal_append_stamped(&wal, &write1, SF_WAL_RETIRE,
                                                 NULL, 0, no_origin, 12, &seq)
                         : sf_wal_append_stamped(&wal, &gap, SF_WAL_NOOP, NULL,
                                                 0, NULL, 0, &seq);
        assert(ok && !sf_index_load(&index_state, &wal));
        assert(sf_wal_truncate(&wal, seq));
    }
    assert(sf_index_load(&index_state, &wal) && index_state.self == 5);
    assert(!sf_index_apply(&index_state, 9, wal.next_seq, 2, &write1, NULL, 0,
                           NULL, 0, 0, 0));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

static bool limit_file(uint64_t size, struct rlimit *saved)
{
    struct rlimit small;
    assert(getrlimit(RLIMIT_FSIZE, saved) == 0);
    small = *saved;
    small.rlim_cur = (rlim_t)size;
    // Cygwin 2.5 refuses the limit (EINVAL): then nothing fails below.
    return setrlimit(RLIMIT_FSIZE, &small) == 0;
}

// Disk full (EFBIG under RLIMIT_FSIZE here, ENOSPC in the field) at each
// step: the failed write is not in the index or the WAL, and a rename cut
// between its two records leaves both names, never neither.
static void test_disk_full(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    struct rlimit saved;
#ifdef SIGXFSZ
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN); // EFBIG instead of a kill
#endif
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    // First write of a fresh WAL: its IDENT record does not fit.
    bool limited = limit_file(20, &saved);
    bool wrote = sf_index_write(&index_state, &wal, "/r", 0, "data", 4, NULL);
    assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
    assert(limited || wrote); // some systems do not enforce the limit
    if (!wrote)
        assert(index_state.self == 0 && wal.valid_end == 0 &&
               !sf_index_exists(&index_state, "/r", &(bool){0}));
    if (!wrote)
        assert(sf_index_write(&index_state, &wal, "/r", 0, "data", 4, NULL));

    // Overwrite that does not fit: old contents stay, in memory and on disk.
    uint64_t end = wal.valid_end;
    static uint8_t big[4096];
    memset(big, 'z', sizeof big);
    limited = limit_file(end + 100, &saved);
    wrote = sf_index_write(&index_state, &wal, "/r", 0, big, sizeof big, NULL);
    assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
    assert(limited || wrote);
    if (!wrote) {
        assert(wal.valid_end == end);
        expect_value("/r", "data");
    }

    // Rename is one record: if it does not fit, neither name changes.
    assert(sf_index_write(&index_state, &wal, "/r", 0, "data", 4, NULL));
    end = wal.valid_end;
    limited = limit_file(end + 55 + 20, &saved);
    bool renamed = sf_index_rename(&index_state, &wal, "/r", "/s", NULL, NULL);
    assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
#ifdef SIGXFSZ
    signal(SIGXFSZ, old);
#endif
    assert(limited || renamed);
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index_state, &wal));
    bool is_dir = false;
    if (renamed) {
        expect_value("/s", "data");
        assert(!sf_index_exists(&index_state, "/r", &is_dir));
    } else {
        expect_value("/r", "data");
        assert(!sf_index_exists(&index_state, "/s", &is_dir));
    }
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// If the preflight ever let through a record that replay rejects, the record
// is taken back out of the WAL. Forced here by moving last_seq past the WAL.
static void test_rollback(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/k", 0, "old", 3, NULL));
    uint64_t tip = wal.next_seq, end = wal.valid_end;
    index_state.last_seq = UINT64_MAX - 1;
    assert(!sf_index_write(&index_state, &wal, "/k", 0, "new", 3, NULL));
    assert(wal.next_seq == tip && wal.valid_end == end &&
           index_state.last_seq == tip - 1);
    expect_value("/k", "old");
    assert(sf_index_write(&index_state, &wal, "/k", 0, "new", 3, NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    expect_value("/k", "new");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// Rename argument edges, and a tag carrying a value moving with its path.
static void test_rename_args(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/a", 0, "A", 1, NULL));
    static const uint8_t tag[] = "t/a\0color";
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, tag,
                           sizeof tag - 1, (const uint8_t *)"red", 3, NULL));
    uint64_t tip = wal.next_seq;
    assert(!sf_index_rename(&index_state, &wal, "/a", "/b/../c", NULL, NULL));
    assert(!sf_index_rename(&index_state, &wal, "/a", "/", NULL, NULL));
    assert(!sf_index_rename(&index_state, &wal, "/missing", "/c", NULL, NULL));
    assert(!sf_index_rename(NULL, &wal, "/a", "/c", NULL, NULL));
    assert(sf_index_rename(&index_state, &wal, "/a", "/a", NULL, NULL));
    assert(wal.next_seq == tip); // nothing logged by any of the above
    assert(sf_index_rename(&index_state, &wal, "/a", "/c", NULL, NULL));
    SfIndexRef refs[2];
    size_t count = 0;
    assert(sf_index_tags(&index_state, "/c", refs, 2, &count) && count == 1 &&
           key_is(&refs[0], "color"));
    static const uint8_t moved[] = "t/c\0color";
    unsigned hits = 0;
    for (uint32_t i = 0; i < index_state.entry_count; i++) {
        const SfIndexSlot *slot = &index_state.slots[i];
        if (!slot->live || slot->key_len != sizeof moved - 1 ||
            memcmp(index_state.keys + slot->key_off, moved, slot->key_len))
            continue;
        uint8_t rec[SF_WAL_RECORD_MAX];
        assert(slot->rec_len <= sizeof rec &&
               pread(wal.fd, rec, slot->rec_len, (off_t)slot->rec_off) ==
                   (ssize_t)slot->rec_len);
        const uint8_t *v = NULL;
        size_t vl = 0;
        assert(sf_wal_parse_record(rec, slot->rec_len, NULL, NULL, NULL, NULL,
                                   &v, &vl));
        hits += vl == 3 && !memcmp(v, "red", 3);
    }
    assert(hits == 1); // the tag's value moved with it
    // Listing: a name that prefixes another sorts first; a raw key for "/"
    // itself is not a child of "/".
    static const uint8_t root_dir[] = "d/";
    assert(sf_index_commit(&index_state, &wal, SF_WAL_PUT, root_dir,
                           sizeof root_dir - 1, NULL, 0, NULL));
    assert(sf_index_write(&index_state, &wal, "/cab", 0, "x", 1, NULL));
    SfIndexEntry entries[4];
    assert(sf_index_list(&index_state, "/", entries, 4, &count) &&
           count == 2 && child_is(&entries[0], "c", SF_INDEX_FILE) &&
           child_is(&entries[1], "cab", SF_INDEX_FILE));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

static bool put_v2(SfIndex *index, SfWal *wal, const char *path,
                   const void *value, size_t len)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = path_key(key, path);
    return sf_index_commit(index, wal, SF_WAL_PUT, key, key_len, value, len,
                           NULL);
}

static bool del_v2(SfIndex *index, SfWal *wal, const char *path)
{
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = path_key(key, path);
    return sf_index_commit(index, wal, SF_WAL_DELETE, key, key_len, NULL, 0,
                           NULL);
}

static bool keep_all(void *ctx, unsigned version, const uint8_t *record,
                     size_t record_len, unsigned op, const SfStamp *stamp,
                     const uint8_t *key, size_t key_len)
{
    (void)ctx, (void)version, (void)record, (void)record_len, (void)op,
        (void)stamp, (void)key, (void)key_len;
    return true;
}

// Compaction keeps every seq and dot, drops overwritten data, refuses a
// copy that would load to another index, and replaces a stale temp file.
static void test_compact(void)
{
    char tmp[32], side[48];
    fresh(tmp);
    snprintf(side, sizeof side, "%s.compact", tmp);
    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    assert(sf_index_load(&index_state, &wal));
    static char big[4096];
    memset(big, 'x', sizeof big);
    for (int i = 0; i < 50; i++)
        assert(put_v2(&index_state, &wal, "/k", big, sizeof big));
    assert(put_v2(&index_state, &wal, "/gone", big, sizeof big));
    assert(del_v2(&index_state, &wal, "/gone"));
    assert(put_v2(&index_state, &wal, "/re", "1", 1));
    assert(del_v2(&index_state, &wal, "/re"));
    assert(put_v2(&index_state, &wal, "/re", "2", 1));
    for (int i = 0; i < 80; i++) { // kept data larger than the copy buffer
        char path[16];
        snprintf(path, sizeof path, "/many/%d", i);
        assert(put_v2(&index_state, &wal, path, big, sizeof big));
    }
    assert(put_v2(&index_state, &wal, "/k", "", 0));
    assert(put_v2(&index_state, &wal, "/k", "end", 3));
    uint64_t next = wal.next_seq, lamport = index_state.lamport;
    off_t size = lseek(wal.fd, 0, SEEK_END);
    // An index that disagrees with the log must not be written back.
    index_state.lamport++;
    assert(!sf_index_compact(&index_state, &wal, tmp));
    assert(lseek(wal.fd, 0, SEEK_END) == size && access(side, F_OK) < 0);
    index_state.lamport = lamport;
    // What a killed compaction left does not stop the next one.
    int fd = open(side, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "junk", 4) == 4 && close(fd) == 0);
    assert(sf_index_compact(&index_state, &wal, tmp));
    off_t small = lseek(wal.fd, 0, SEEK_END);
    assert(wal.next_seq == next && small < size * 2 / 3 &&
           access(side, F_OK) < 0);
    // The tombstone stays (not yet collected), so "/gone" stays gone.
    expect_value("/k", "end");
    assert(!sf_index_exists(&index_state, "/gone", NULL));
    // One data record per key (its winner) is left; the rest are NOOPs.
    uint32_t data = 0;
    for (uint64_t seq = 1; seq < next; seq++) {
        static uint8_t record[SF_WAL_RECORD_MAX];
        size_t len, key_len, value_len;
        unsigned op;
        uint64_t got;
        const uint8_t *key, *value;
        assert(sf_wal_read(&wal, seq, record, sizeof record, &len) &&
               sf_wal_parse_record(record, len, &op, &got, &key, &key_len,
                                   &value, &value_len) && got == seq);
        data += op == SF_WAL_PUT || op == SF_WAL_DELETE;
    }
    assert(data == index_state.entry_count);
    // A file already at the temp path is someone else's, even an empty one
    // that would open as a WAL: refuse, keep it.
    fd = open(side, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && close(fd) == 0);
    SfWal other;
    assert(!sf_wal_compact_to(&wal, side, keep_all, NULL, &other));
    struct stat st;
    assert(stat(side, &st) == 0 && st.st_size == 0 && unlink(side) == 0);
    // Appends continue on the new file; compacting twice changes nothing.
    assert(put_v2(&index_state, &wal, "/k", "more", 4));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    expect_value("/k", "more");
    assert(sf_index_compact(&index_state, &wal, tmp));
    small = lseek(wal.fd, 0, SEEK_END);
    assert(sf_index_compact(&index_state, &wal, tmp));
    assert(lseek(wal.fd, 0, SEEK_END) == small);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    // v1 records carry no stamp to keep in a NOOP: they are copied as is.
    fresh(tmp);
    assert(sf_wal_open(&wal, tmp, true, true));
    put_path(&wal, "/v1", "a", 1);
    put_path(&wal, "/v1", "b", 2);
    assert(sf_index_load(&index_state, &wal));
    size = lseek(wal.fd, 0, SEEK_END);
    assert(sf_index_compact(&index_state, &wal, tmp));
    assert(lseek(wal.fd, 0, SEEK_END) == size);
    expect_value("/v1", "b");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
}

// A pending-sync session reopened by staging leaves a fresh session; if that
// staging fails the new session is discarded, not left for idle commit.
static void test_pending_reopen_discard(void)
{
    assert(!sf_index_write(NULL, NULL, "/x", 0, "a", 1, NULL));
    assert(!sf_index_truncate(NULL, NULL, "/x", 0, NULL));
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(!sf_index_write(NULL, &wal, "/x", 0, "a", 1, NULL));
    assert(!sf_index_truncate(NULL, &wal, "/x", 0, NULL));
    assert(sf_index_write(&index_state, &wal, "/p", 0, "old", 3, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/p", 0, "new", 3));
    wal.fail_sync = 0;
    assert(!sf_index_session_commit(&index_state, &wal, "/p"));
    wal.fail_sync = -1;
    static uint8_t big[SF_INLINE_MAX + 1];
    memset(big, 'x', sizeof big);
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_stage_write(&index_state, &wal, "/p", 0, big,
                                 sizeof big));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_session_count(&index_state) == 0);
    uint64_t now = sf_index_now_ms();
    assert(sf_index_sessions_tick(&index_state, &wal,
                                  now + SF_SESSION_IDLE_MS + 1000));
    expect_value("/p", "new");

    assert(sf_index_write(&index_state, &wal, "/t", 0, "old", 3, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/t", 0, "new", 3));
    wal.fail_sync = 0;
    assert(!sf_index_session_commit(&index_state, &wal, "/t"));
    wal.fail_sync = -1;
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_stage_truncate(&index_state, &wal, "/t",
                                    UINT64_C(1) << 40));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_session_count(&index_state) == 0);
    assert(sf_index_sessions_tick(&index_state, &wal,
                                  now + SF_SESSION_IDLE_MS + 1000));
    expect_value("/t", "new");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Rollback ids and the conflict collision cache are charged to mem_cap and
// released.
static void test_charge_transients(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    static uint8_t data[SF_INLINE_MAX + 2 * SF_CHUNK_SIZE];
    memset(data, 'r', sizeof data);
    assert(sf_index_write(&index_state, &wal, "/r", 0, data, sizeof data,
                          NULL));
    uint64_t used = index_state.mem_used;
    uint64_t before = wal.valid_end;
    uint64_t cap = index_state.mem_cap;
    index_state.mem_cap = used + 8;
    assert(!sf_index_stage_write(&index_state, &wal, "/r", SF_CHUNK_SIZE - 2,
                                 "abcd", 4));
    index_state.mem_cap = cap;
    assert(index_state.mem_used == used && wal.valid_end == before);
    assert(sf_index_session_count(&index_state) == 0);
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/r", &size) && size == sizeof data);

    remote_v3(&wal, 101, 1, 1, "/c.txt", "one", 3, 1000000000, false, NULL);
    remote_v3(&wal, 202, 1, 2, "/c.txt", "two", 3, 1000000000, false, NULL);
    used = index_state.mem_used;
    ConflictList list;
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list));
    assert(index_state.mem_used == used);
    const uint8_t *v = NULL;
    size_t vl = 0;
    assert(!sf_index_lookup(&index_state,
                            "/c.sync-conflict-missing.txt", &v, &vl));
    assert(index_state.mem_used == used);
    index_state.mem_cap = used;
    assert(!sf_index_lookup(&index_state,
                            "/c.sync-conflict-missing.txt", &v, &vl));
    assert(index_state.mem_used == used);
    memset(&list, 0, sizeof list);
    assert(sf_index_conflicts(&index_state, collect_conflict, &list) &&
           list.count >= 1);
    assert(index_state.mem_used == used &&
           index_state.mem_used <= index_state.mem_cap);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void copy_path(const char *from, const char *to)
{
    int in = open(from, O_RDONLY);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(in >= 0 && out >= 0);
    static uint8_t buf[65536];
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        assert(n >= 0);
        if (!n)
            break;
        assert(write(out, buf, (size_t)n) == n);
    }
    assert(close(in) == 0 && close(out) == 0);
}

static void write_prefix(const char *path, const uint8_t *bytes, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    if (len)
        assert(write(fd, bytes, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

// Record boundaries and midpoints of a log with concurrent versions: every
// cut replays to one of the committed versions, never a mix or a crash.
static void test_conflict_powerloss(void)
{
    char master[32], cut[32];
    fresh(master);
    fresh(cut);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, master, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/f", 0, "v1", 2, NULL));
    uint64_t s1 = wal.next_seq - 1;
    remote_v3(&wal, 101, 1, 10, "/f", "A", 1, 1000, false, NULL);
    uint64_t s2 = wal.next_seq - 1;
    remote_v3(&wal, 202, 1, 20, "/f", "B", 1, 1000, false, NULL);
    uint64_t s3 = wal.next_seq - 1;
    assert(sf_wal_close(&wal));
    static uint8_t all[64 * 1024];
    int fd = open(master, O_RDONLY);
    assert(fd >= 0);
    ssize_t got = read(fd, all, sizeof all);
    assert(got > 0);
    size_t master_size = (size_t)got;
    close(fd);
    uint64_t bound[64];
    SfWal src;
    assert(sf_wal_open(&src, master, false, false));
    uint64_t records = src.next_seq - 1;
    assert(records < 60);
    uint64_t off = 0;
    bound[0] = 0;
    for (uint64_t seq = 1; seq <= records; seq++) {
        static uint8_t rec[SF_WAL_RECORD_MAX];
        size_t len = 0;
        assert(sf_wal_read(&src, seq, rec, sizeof rec, &len));
        off += len;
        bound[seq] = off;
    }
    assert(sf_wal_close(&src) && off == master_size);
    static const char *versions[] = {"v1", "A", "B"};
    for (int mid = 0; mid < 2; mid++) {
        for (uint64_t r = 0; r <= records; r++) {
            if (mid && !r)
                continue;
            uint64_t done = mid ? r - 1 : r;
            uint64_t at = mid ? bound[r - 1] + (bound[r] - bound[r - 1]) / 2
                              : bound[r];
            if (!at)
                continue;
            write_prefix(cut, all, (size_t)at);
            SfWal w;
            assert(sf_wal_open(&w, cut, false, true));
            SfIndex check;
            sf_index_init(&check);
            assert(sf_index_load(&check, &w));
            unsigned stage = done >= s1 ? 1 : 0;
            if (done >= s2)
                stage = 2;
            if (done >= s3)
                stage = 3;
            const uint8_t *v = NULL;
            size_t vl = 0;
            if (!stage)
                assert(!sf_index_lookup(&check, "/f", &v, &vl));
            else
                assert(sf_index_lookup(&check, "/f", &v, &vl) &&
                       vl == strlen(versions[stage - 1]) &&
                       !memcmp(v, versions[stage - 1], vl));
            SfIndexEntry entries[8];
            size_t count = 0;
            assert(sf_index_list(&check, "/", entries, 8, &count));
            assert(count == stage);
            unsigned seen = 0;
            for (size_t i = 0; i < count; i++) {
                char path[128];
                assert(entries[i].name_len < 120);
                snprintf(path, sizeof path, "/%.*s",
                         (int)entries[i].name_len, (const char *)entries[i].name);
                uint64_t size = 0;
                if (!sf_index_size(&check, path, &size) || size != 2)
                    assert(sf_index_size(&check, path, &size) && size == 1);
                char buf[8];
                size_t gotlen = 0;
                assert(sf_index_read(&check, path, 0, buf, size, &gotlen) ==
                           SF_INDEX_READ_OK &&
                       gotlen == size);
                bool match = false;
                for (unsigned k = 0; k < stage; k++)
                    if (size == strlen(versions[k]) &&
                        !memcmp(buf, versions[k], size))
                        match = true;
                assert(match);
                seen++;
            }
            assert(seen == stage);
            sf_index_free(&check);
            assert(sf_wal_close(&w));
            assert(unlink(cut) == 0);
        }
    }
    assert(unlink(master) == 0);
    sf_index_init(&index_state);
}

static bool big_file_version(const uint8_t *buf, size_t len,
                             const uint8_t *big, size_t big_len)
{
    return len == big_len && !memcmp(buf, big, len);
}

// Check every visible file is one of the committed versions of its path.
static void check_version_cut(const SfIndex *index, const uint8_t *big,
                              size_t big_len, bool reclaimed)
{
    SfIndexEntry entries[8];
    size_t count = 0;
    assert(sf_index_list(index, "/", entries, 8, &count));
    char names[8][128];
    assert(count <= 8);
    for (size_t i = 0; i < count; i++) {
        assert(entries[i].name_len < 120);
        memcpy(names[i], entries[i].name, entries[i].name_len);
        names[i][entries[i].name_len] = 0;
    }
    static uint8_t buf[70000];
    unsigned f_versions = 0, g_present = 0, c_count = 0, c_a = 0, c_b = 0;
    bool c_main_b = false;
    for (size_t i = 0; i < count; i++) {
        char path[130];
        snprintf(path, sizeof path, "/%.120s", names[i]);
        uint64_t size = 0;
        assert(sf_index_size(index, path, &size));
        assert(size <= sizeof buf);
        size_t got = 0;
        if (size)
            assert(sf_index_read(index, path, 0, buf, (size_t)size, &got) ==
                       SF_INDEX_READ_OK &&
                   got == size);
        if (!strcmp(names[i], "f")) {
            assert((size == 3 && !memcmp(buf, "new", 3)) ||
                   (!reclaimed && big_file_version(buf, (size_t)size, big,
                                                   big_len)));
            f_versions++;
        } else if (!strcmp(names[i], "g")) {
            assert(!reclaimed && size == 1 && buf[0] == 'G');
            g_present++;
        } else if (!strcmp(names[i], "c") ||
                   !strncmp(names[i], "c.sync-conflict-", 16)) {
            if (size == 1 && buf[0] == 'A') {
                c_count++;
                c_a++;
            } else if (size == 1 && buf[0] == 'B') {
                c_count++;
                c_b++;
                if (!strcmp(names[i], "c"))
                    c_main_b = true;
            } else
                assert(!"unexpected c version");
        } else
            assert(!"unexpected file");
    }
    (void)f_versions;
    (void)g_present;
    assert(c_a <= 1 && c_b <= 1 && c_count <= 2);
    if (c_count == 2)
        assert(c_main_b);
}

static void build_compact_master(const char *master, uint8_t *big,
                                 size_t big_len)
{
    for (size_t i = 0; i < big_len; i++)
        big[i] = (uint8_t)(i * 13 + 7);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, master, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/f", 0, big, big_len, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/f", 0, "new", 3));
    assert(sf_index_stage_truncate(&index_state, &wal, "/f", 3));
    assert(sf_index_session_commit(&index_state, &wal, "/f"));
    assert(sf_index_write(&index_state, &wal, "/g", 0, "G", 1, NULL));
    assert(sf_index_remove(&index_state, &wal, "/g", NULL));
    remote_v3(&wal, 101, 1, 10, "/c", "A", 1, 1000, false, NULL);
    remote_v3(&wal, 202, 1, 20, "/c", "B", 1, 1000, false, NULL);
    assert(sf_wal_close(&wal));
    sf_index_init(&index_state);
}

static size_t read_file(const char *path, uint8_t *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t n = read(fd, buf, cap);
    assert(n >= 0 && close(fd) == 0);
    return (size_t)n;
}

// Compact and reclaim copies are cut at every record boundary; every prefix
// replays to committed versions. Interrupted rewrites leave the old WAL.
static void test_compact_reclaim_powerloss(void)
{
    char master[32], work[32], cut[32];
    fresh(master);
    fresh(work);
    fresh(cut);
    static uint8_t big[70000];
    build_compact_master(master, big, sizeof big);
    static uint8_t compacted[256 * 1024], reclaimed[256 * 1024];
    SfWal wal;
    sf_index_init(&index_state);
    copy_path(master, work);
    assert(sf_wal_open(&wal, work, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_compact(&index_state, &wal, work));
    assert(sf_wal_close(&wal));
    size_t compact_size = read_file(work, compacted, sizeof compacted);
    copy_path(master, work);
    assert(sf_wal_open(&wal, work, true, true) &&
           sf_index_load(&index_state, &wal));
    index_state.gc_candidate = 0;
    assert(sf_index_reclaim(&index_state, &wal, work));
    assert(sf_wal_close(&wal));
    size_t reclaimed_size = read_file(work, reclaimed, sizeof reclaimed);
    assert(reclaimed_size < compact_size);
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t *bytes = pass ? reclaimed : compacted;
        size_t total = pass ? reclaimed_size : compact_size;
        write_prefix(work, bytes, total);
        SfWal src;
        assert(sf_wal_open(&src, work, false, false));
        uint64_t records = src.next_seq - 1;
        uint64_t bound[64];
        assert(records < 60);
        uint64_t off = 0;
        bound[0] = 0;
        for (uint64_t seq = 1; seq <= records; seq++) {
            static uint8_t rec[SF_WAL_RECORD_MAX];
            size_t len = 0;
            assert(sf_wal_read(&src, seq, rec, sizeof rec, &len));
            off += len;
            bound[seq] = off;
        }
        assert(off == total);
        assert(sf_wal_close(&src));
        for (uint64_t r = 1; r <= records; r++) {
            write_prefix(cut, bytes, (size_t)bound[r]);
            SfWal w;
            assert(sf_wal_open(&w, cut, false, true));
            SfIndex check;
            sf_index_init(&check);
            assert(sf_index_load(&check, &w));
            check_version_cut(&check, big, sizeof big, pass == 1);
            sf_index_free(&check);
            assert(sf_wal_close(&w));
        }
    }
    // A failed copy write (RLIMIT_FSIZE) leaves the old log and retries.
    for (int reclaim = 0; reclaim < 2; reclaim++) {
        copy_path(master, work);
        assert(sf_wal_open(&wal, work, true, true) &&
               sf_index_load(&index_state, &wal));
        index_state.gc_candidate = 0;
        struct rlimit saved;
#ifdef SIGXFSZ
        void (*old)(int) = signal(SIGXFSZ, SIG_IGN);
#endif
        bool limited = limit_file(1, &saved);
        bool ok = reclaim ? sf_index_reclaim(&index_state, &wal, work)
                          : sf_index_compact(&index_state, &wal, work);
        if (limited)
            assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
#ifdef SIGXFSZ
        signal(SIGXFSZ, old);
#endif
        assert(limited || ok);
        if (limited)
            assert(!ok);
        if (limited) {
            assert(sf_wal_close(&wal));
            assert(sf_wal_open(&wal, work, false, true) &&
                   sf_index_load(&index_state, &wal));
        }
        expect_value("/f", "new");
        bool is_dir = false;
        assert(!sf_index_exists(&index_state, "/g", &is_dir));
        assert(reclaim ? sf_index_reclaim(&index_state, &wal, work)
                       : sf_index_compact(&index_state, &wal, work));
        assert(sf_wal_close(&wal));
    }
    // A directory sync failure after reclaim installs the matching index but
    // refuses further appends until reopen; the copy still replays.
    copy_path(master, work);
    assert(sf_wal_open(&wal, work, true, true) &&
           sf_index_load(&index_state, &wal));
    index_state.gc_candidate = 0;
    wal.fail_replace_sync = 0;
    assert(!sf_index_reclaim(&index_state, &wal, work));
    assert(wal.next_seq == UINT64_MAX);
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, work, false, true));
    assert(sf_index_load(&index_state, &wal));
    expect_value("/f", "new");
    check_version_cut(&index_state, big, sizeof big, true);
    assert(sf_wal_close(&wal));
    assert(unlink(master) == 0 && unlink(work) == 0 && unlink(cut) == 0);
    sf_index_init(&index_state);
}

// Failure at each commit path: allocations, WAL append, short write and sync
// leave no stale index state and a replayable log.
static void test_failure_injection_paths(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    bool is_dir = false;
    // create (dir/file), write, shrink, extend, remove, rename under WAL
    // append failure; nothing changes and the retry succeeds.
    wal.fail_append = 0;
    assert(!sf_index_create(&index_state, &wal, "/d", true, NULL));
    wal.fail_append = -1;
    assert(!sf_index_exists(&index_state, "/d", &is_dir));
    assert(sf_index_create(&index_state, &wal, "/d", true, NULL));
    wal.fail_append = 0;
    assert(!sf_index_create(&index_state, &wal, "/d/f", false, NULL));
    wal.fail_append = -1;
    assert(!sf_index_exists(&index_state, "/d/f", &is_dir));
    assert(sf_index_create(&index_state, &wal, "/d/f", false, NULL));
    wal.fail_append = 0;
    assert(!sf_index_write(&index_state, &wal, "/d/f", 0, "abc", 3, NULL));
    wal.fail_append = -1;
    expect_value("/d/f", "");
    assert(sf_index_write(&index_state, &wal, "/d/f", 0, "abc", 3, NULL));
    wal.fail_append = 0;
    assert(!sf_index_truncate(&index_state, &wal, "/d/f", 1, NULL));
    wal.fail_append = -1;
    expect_value("/d/f", "abc");
    assert(sf_index_truncate(&index_state, &wal, "/d/f", 1, NULL));
    expect_value("/d/f", "a");
    wal.fail_append = 0;
    assert(!sf_index_write(&index_state, &wal, "/d/f", 10, "z", 1, NULL));
    wal.fail_append = -1;
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/d/f", &size) && size == 1);
    assert(sf_index_write(&index_state, &wal, "/d/f", 10, "z", 1, NULL));
    assert(sf_index_size(&index_state, "/d/f", &size) && size == 11);
    wal.fail_append = 0;
    assert(!sf_index_rename(&index_state, &wal, "/d/f", "/d/g", NULL, NULL));
    wal.fail_append = -1;
    assert(sf_index_exists(&index_state, "/d/f", &is_dir));
    assert(sf_index_rename(&index_state, &wal, "/d/f", "/d/g", NULL, NULL));
    wal.fail_append = 0;
    assert(!sf_index_remove(&index_state, &wal, "/d/g", NULL));
    wal.fail_append = -1;
    assert(sf_index_exists(&index_state, "/d/g", &is_dir));
    // Allocation failure on a rename needing a new slot changes nothing.
    assert(sf_index_write(&index_state, &wal, "/src", 0, "S", 1, NULL));
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_rename(&index_state, &wal, "/src", "/newdst", NULL, NULL));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_exists(&index_state, "/src", &is_dir));
    assert(!sf_index_exists(&index_state, "/newdst", &is_dir));
    assert(sf_index_rename(&index_state, &wal, "/src", "/newdst", NULL, NULL));
    // Remote conflict record: write and allocation failure reject cleanly.
    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = path_key(key, "/conf");
    static uint8_t value[64];
    for (int origin = 0; origin < 2; origin++) {
        char scratch[32];
        fresh(scratch);
        SfWal peer;
        assert(sf_wal_open(&peer, scratch, true, true));
        put_be64_test(value, 1);
        put_be64_test(value + 8, 1000);
        value[16] = 0;
        value[17] = 0;
        value[SF_VERSION_HEAD] = (uint8_t)('P' + origin);
        SfStamp stamp = {(uint32_t)(300 + origin), 1, 10 + (uint64_t)origin};
        assert(sf_wal_append_version(&peer, 3, &stamp, SF_WAL_PUT, key,
                                     key_len, value, SF_VERSION_HEAD + 1,
                                     NULL));
        static uint8_t rec[SF_WAL_RECORD_MAX];
        size_t rlen = 0;
        assert(sf_wal_read(&peer, 1, rec, sizeof rec, &rlen));
        assert(sf_wal_close(&peer));
        uint64_t tip = wal.next_seq;
        if (origin == 0) {
            wal.fail_append = 0;
            assert(sf_index_commit_remote(&index_state, &wal, rec, rlen) ==
                   SF_INDEX_REMOTE_REJECTED);
            wal.fail_append = -1;
            assert(wal.next_seq == tip);
            assert(!sf_index_exists(&index_state, "/conf", &is_dir));
        } else {
            index_state.gc_candidate = 0; // or it logs a HORIZON to make room
            sf_index_set_alloc_fail(&index_state, 0);
            assert(sf_index_commit_remote(&index_state, &wal, rec, rlen) ==
                   SF_INDEX_REMOTE_REJECTED);
            sf_index_set_alloc_fail(&index_state, -1);
            index_state.gc_candidate = UINT64_MAX;
            assert(wal.next_seq == tip);
        }
        assert(sf_index_commit_remote(&index_state, &wal, rec, rlen) ==
               SF_INDEX_REMOTE_APPLIED);
        assert(unlink(scratch) == 0);
    }
    // Sync failure at create/remove/rename returns false while the applied
    // record stays replayable; a later sync makes it durable.
    wal.fail_sync = 0;
    assert(!sf_index_create(&index_state, &wal, "/d/sync", true, NULL));
    wal.fail_sync = -1;
    assert(sf_index_exists(&index_state, "/d/sync", &is_dir) && is_dir);
    wal.fail_sync = 0;
    assert(!sf_index_remove(&index_state, &wal, "/d/sync", NULL));
    wal.fail_sync = -1;
    assert(!sf_index_exists(&index_state, "/d/sync", &is_dir));
    wal.fail_sync = 0;
    assert(!sf_index_rename(&index_state, &wal, "/newdst", "/after", NULL,
                            NULL));
    wal.fail_sync = -1;
    assert(sf_index_exists(&index_state, "/after", &is_dir));
    assert(sf_wal_sync(&wal));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    expect_value("/after", "S");
    // Short writes (RLIMIT_FSIZE) at create, write, shrink, extend, remove and
    // rename leave the old state and retry cleanly.
    struct rlimit saved;
#ifdef SIGXFSZ
    void (*old)(int) = signal(SIGXFSZ, SIG_IGN);
#endif
    const char *ops[6] = {"create", "write", "shrink", "extend", "remove",
                          "rename"};
    for (int i = 0; i < 6; i++) {
        if (sf_index_exists(&index_state, "/moved", &is_dir))
            assert(sf_index_remove(&index_state, &wal, "/moved", NULL));
        if (sf_index_exists(&index_state, "/short", &is_dir))
            assert(sf_index_remove(&index_state, &wal, "/short", NULL));
        assert(sf_index_write(&index_state, &wal, "/short", 0, "hello", 5,
                              NULL));
        uint64_t end = wal.valid_end;
        bool limited = limit_file(end + 5, &saved);
        bool ok = false;
        if (!strcmp(ops[i], "create"))
            ok = sf_index_create(&index_state, &wal, "/sd", true, NULL);
        else if (!strcmp(ops[i], "write"))
            ok = sf_index_write(&index_state, &wal, "/short", 0,
                                "abcdefghijklmnop", 16, NULL);
        else if (!strcmp(ops[i], "shrink"))
            ok = sf_index_truncate(&index_state, &wal, "/short", 2, NULL);
        else if (!strcmp(ops[i], "extend"))
            ok = sf_index_write(&index_state, &wal, "/short", 20000, "e", 1,
                                NULL);
        else if (!strcmp(ops[i], "remove"))
            ok = sf_index_remove(&index_state, &wal, "/short", NULL);
        else
            ok = sf_index_rename(&index_state, &wal, "/short", "/moved",
                                 NULL, NULL);
        if (limited)
            assert(setrlimit(RLIMIT_FSIZE, &saved) == 0);
        assert(limited || ok);
        if (limited && !ok) {
            // State stays as before the unfinished record.
            if (!strcmp(ops[i], "create"))
                assert(!sf_index_exists(&index_state, "/sd", &is_dir));
            else if (!strcmp(ops[i], "remove"))
                expect_value("/short", "hello");
            else if (!strcmp(ops[i], "rename")) {
                expect_value("/short", "hello");
                assert(!sf_index_exists(&index_state, "/moved", &is_dir));
            } else if (!strcmp(ops[i], "shrink") ||
                       !strcmp(ops[i], "extend")) {
                expect_value("/short", "hello");
            }
        }
        // Finish the operation after the limit is gone.
        if (!strcmp(ops[i], "create"))
            assert(sf_index_exists(&index_state, "/sd", &is_dir) ||
                   sf_index_create(&index_state, &wal, "/sd", true, NULL));
        else if (!strcmp(ops[i], "write"))
            assert(sf_index_write(&index_state, &wal, "/short", 0,
                                  "abcdefghijklmnop", 16, NULL));
        else if (!strcmp(ops[i], "shrink")) {
            if (sf_index_size(&index_state, "/short", &size) && size != 2)
                assert(sf_index_truncate(&index_state, &wal, "/short", 2,
                                         NULL));
        } else if (!strcmp(ops[i], "extend")) {
            if (sf_index_size(&index_state, "/short", &size) && size < 20001)
                assert(sf_index_write(&index_state, &wal, "/short", 20000, "e",
                                      1, NULL));
        } else if (!strcmp(ops[i], "remove")) {
            if (sf_index_exists(&index_state, "/short", &is_dir))
                assert(sf_index_remove(&index_state, &wal, "/short", NULL));
        } else if (sf_index_exists(&index_state, "/short", &is_dir))
            assert(sf_index_rename(&index_state, &wal, "/short", "/moved",
                                   NULL, NULL));
    }
#ifdef SIGXFSZ
    signal(SIGXFSZ, old);
#endif
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    bool has_short = sf_index_exists(&index_state, "/short", &is_dir);
    bool has_moved = sf_index_exists(&index_state, "/moved", &is_dir);
    assert(has_short || has_moved);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// A directory sync failure after the replacement rename still installs the
// index matching the new WAL, while writes stay refused.
static void test_replace_sync_failure(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/a", 0, "firstlong", 9, NULL));
    assert(sf_index_write(&index_state, &wal, "/a", 0, "new", 3, NULL));
    wal.fail_replace_sync = 0;
    assert(!sf_index_compact(&index_state, &wal, tmp));
    assert(wal.next_seq == UINT64_MAX);
    expect_value("/a", "newstlong");
    assert(!sf_index_write(&index_state, &wal, "/a", 0, "x", 1, NULL));
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, true));
    assert(sf_index_load(&index_state, &wal));
    expect_value("/a", "newstlong");
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Namespace identity changes keep the generation stable across edits and
// compaction and move on remove, rename and replacement.
static void test_generation(void)
{
    char tmp[32];
    fresh(tmp);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t root = 1, g1 = 0, g2 = 0, g3 = 0;
    bool is_dir = false;
    assert(sf_index_generation(&index_state, "/", &root) && root == 0);
    assert(!sf_index_generation(&index_state, "/missing", &g1));
    assert(sf_index_write(&index_state, &wal, "/g", 0, "a", 1, NULL));
    assert(sf_index_generation(&index_state, "/g", &g1));
    assert(sf_index_write(&index_state, &wal, "/g", 0, "b", 1, NULL));
    assert(sf_index_generation(&index_state, "/g", &g2) && g2 == g1);
    assert(sf_index_remove(&index_state, &wal, "/g", NULL));
    assert(!sf_index_generation(&index_state, "/g", &g3));
    assert(sf_index_write(&index_state, &wal, "/g", 0, "c", 1, NULL));
    assert(sf_index_generation(&index_state, "/g", &g3) && g3 != g1);

    assert(sf_index_write(&index_state, &wal, "/s", 0, "src", 3, NULL));
    assert(sf_index_write(&index_state, &wal, "/t", 0, "tgt", 3, NULL));
    uint64_t tg1 = 0, tg2 = 0, src_gen = 0, dst_gen = 0;
    assert(sf_index_generation(&index_state, "/t", &tg1));
    assert(sf_index_rename(&index_state, &wal, "/s", "/t", NULL, NULL));
    assert(sf_index_generation(&index_state, "/t", &tg2) && tg2 != tg1);
    assert(!sf_index_generation(&index_state, "/s", &src_gen));
    expect_value("/t", "src");
    assert(sf_index_rename(&index_state, &wal, "/t", "/u", NULL, NULL));
    assert(!sf_index_generation(&index_state, "/t", &tg1));
    assert(sf_index_generation(&index_state, "/u", &dst_gen) && dst_gen);
    assert(sf_index_compact(&index_state, &wal, tmp));
    uint64_t after = 0;
    assert(sf_index_generation(&index_state, "/u", &after) && after == dst_gen);
    assert(sf_index_remove(&index_state, &wal, "/u", NULL));
    assert(!sf_index_generation(&index_state, "/u", &after));

    uint64_t d0 = 0, d1 = 0;
    assert(sf_index_create(&index_state, &wal, "/d", true, NULL));
    assert(sf_index_generation(&index_state, "/d", &d0) && d0);
    assert(sf_index_remove(&index_state, &wal, "/d", NULL));
    assert(!sf_index_exists(&index_state, "/d", &is_dir));
    assert(sf_index_create(&index_state, &wal, "/d", true, NULL));
    assert(sf_index_generation(&index_state, "/d", &d1) && d1 != d0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

// Torn or cut rename records leave either both old names or the new name,
// never a mix; directories move the same way.
static void test_rename_atomic_powerloss(void)
{
    char master[32], cut[32];
    fresh(master);
    fresh(cut);
    SfWal wal;
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, master, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/src", 0, "new", 3, NULL));
    assert(sf_index_write(&index_state, &wal, "/dst", 0, "old", 3, NULL));
    assert(sf_index_write(&index_state, &wal, "/a", 0, "A", 1, NULL));
    uint64_t setup = wal.next_seq - 1;
    uint64_t seq_r1 = 0, seq_r2 = 0, seq_d1 = 0, seq_r3 = 0;
    assert(sf_index_rename(&index_state, &wal, "/src", "/dst", NULL,
                           &seq_r1));
    assert(sf_index_rename(&index_state, &wal, "/a", "/b", NULL, &seq_r2));
    assert(sf_index_create(&index_state, &wal, "/d1", true, &seq_d1));
    assert(sf_index_rename(&index_state, &wal, "/d1", "/d2", NULL, &seq_r3));
    uint64_t records = wal.next_seq - 1;
    assert(sf_wal_close(&wal));
    static uint8_t all[256 * 1024];
    int fd = open(master, O_RDONLY);
    assert(fd >= 0);
    ssize_t got = read(fd, all, sizeof all);
    assert(got > 0);
    size_t master_size = (size_t)got;
    close(fd);
    uint64_t bound[64];
    assert(records < 60);
    SfWal src;
    assert(sf_wal_open(&src, master, false, false));
    uint64_t off = 0;
    bound[0] = 0;
    for (uint64_t seq = 1; seq <= records; seq++) {
        size_t len = 0;
        static uint8_t rec[SF_WAL_RECORD_MAX];
        assert(sf_wal_read(&src, seq, rec, sizeof rec, &len));
        off += len;
        bound[seq] = off;
    }
    assert(sf_wal_close(&src) && off == master_size);
    for (unsigned r = 0; r <= records; r++) {
        for (int mid = 0; mid < 2; mid++) {
            if (mid && !r)
                continue;
            uint64_t done = mid ? r - 1 : r;
            if (done < setup)
                continue;
            uint64_t at = mid ? bound[r - 1] + (bound[r] - bound[r - 1]) / 2
                              : bound[r];
            int cfd = open(cut, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            assert(cfd >= 0 &&
                   write(cfd, all, (size_t)at) == (ssize_t)at &&
                   close(cfd) == 0);
            SfWal w;
            assert(sf_wal_open(&w, cut, false, true));
            assert(sf_index_load(&index_state, &w));
            bool is_dir = false;
            const uint8_t *v = NULL;
            size_t vl = 0;
            bool r1 = done >= seq_r1, r2 = done >= seq_r2;
            bool d1 = done >= seq_d1, r3 = done >= seq_r3;
            if (!r1) {
                assert(sf_index_lookup(&index_state, "/src", &v, &vl) &&
                       vl == 3 && !memcmp(v, "new", 3));
                assert(sf_index_lookup(&index_state, "/dst", &v, &vl) &&
                       vl == 3 && !memcmp(v, "old", 3));
            } else {
                assert(!sf_index_exists(&index_state, "/src", &is_dir));
                assert(sf_index_lookup(&index_state, "/dst", &v, &vl) &&
                       vl == 3 && !memcmp(v, "new", 3));
            }
            if (!r2) {
                assert(sf_index_lookup(&index_state, "/a", &v, &vl) &&
                       vl == 1 && !memcmp(v, "A", 1));
                assert(!sf_index_exists(&index_state, "/b", &is_dir));
            } else {
                assert(!sf_index_exists(&index_state, "/a", &is_dir));
                assert(sf_index_lookup(&index_state, "/b", &v, &vl) &&
                       vl == 1 && !memcmp(v, "A", 1));
            }
            if (!r3) {
                if (!d1)
                    assert(!sf_index_exists(&index_state, "/d1", &is_dir));
                else
                    assert(sf_index_exists(&index_state, "/d1", &is_dir) &&
                           is_dir);
                assert(!sf_index_exists(&index_state, "/d2", &is_dir));
            } else {
                assert(!sf_index_exists(&index_state, "/d1", &is_dir));
                assert(sf_index_exists(&index_state, "/d2", &is_dir) &&
                       is_dir);
            }
            assert(sf_wal_close(&w));
            assert(unlink(cut) == 0);
        }
    }
    assert(unlink(master) == 0);
    sf_index_init(&index_state);
}

// Lowest free fd on POSIX, the handle count on Windows.
static unsigned long open_handles(void)
{
#ifdef _WIN32
    DWORD count = 0;
    assert(GetProcessHandleCount(GetCurrentProcess(), &count));
    return count;
#else
    int fd = dup(1);
    assert(fd >= 0 && close(fd) == 0);
    return (unsigned long)fd;
#endif
}

// In a second process: the WAL is locked, so open fails and keeps no fd.
// 0: refused cleanly, 1: opened, 2: refused but an fd leaked.
static int try_open(const char *path)
{
    SfWal other;
    if (sf_wal_open(&other, path, false, false))
        return 1;
    unsigned long before = open_handles(); // after any first-call setup
    if (sf_wal_open(&other, path, false, false))
        return 1;
    return open_handles() == before ? 0 : 2;
}

int main(int argc, char **argv)
{
    // The child below runs this program again: a forked one would inherit
    // the open-WAL registry and never reach the lock.
    if (argc == 3 && !strcmp(argv[1], "--try-open"))
        return try_open(argv[2]);
    test_compact();
    test_value_compaction();
    test_watermark_without_ident();
    test_bad_paths();
    test_edges_of_limits();
    test_hash_wrap();
    test_dir_children();
    test_stamp();
    test_replay_over_capacity();
    test_grow_largest_record();
    test_replay_rejects();
    test_memory_cap_sessions();
#if SIZE_MAX <= UINT32_MAX
    test_32bit_cap_overflow();
#endif
    test_disk_full();
    test_rollback();
    test_rename_args();
    test_rename_legacy_large();
    test_read_checks();
    test_alloc_failure();
    test_sessions();
    test_stage_failure_discards();
    test_reserve_preserves_sessions();
    test_compact_sessions();
    test_session_powerloss();
    test_conflicts();
    test_conflict_name_edges();
    test_legacy_kill_reclaim();
    test_delete_v2_history();
    test_legacy_chain_reclaim();
    test_conflict_saturated_mtime();
    test_conflict_rename_oseq();
    test_conflict_deep_suffix();
    test_pending_reopen_discard();
    test_charge_transients();
    test_replace_sync_failure();
    test_conflict_powerloss();
    test_compact_reclaim_powerloss();
    test_failure_injection_paths();
    test_generation();
    test_rename_atomic_powerloss();
    test_million_churn();
    char tmp[] = "/tmp/semfs-index-XXXXXX";
    int fd = mkstemp(tmp);
    assert(fd >= 0);
    assert(close(fd) == 0);
    assert(unlink(tmp) == 0);

    SfWal wal;
    assert(sf_wal_open(&wal, tmp, true, true));
    put_path(&wal, "/docs/readme", "hello", 1);
    put_path(&wal, "/docs/guide", "guide", 2);
    put_path(&wal, "/projects/a", "A", 3);
    put_path(&wal, "/readme", "root", 4);
    put_tag(&wal, "/docs/readme", "important", SF_WAL_PUT, 5);
    put_tag(&wal, "/docs/readme", "draft", SF_WAL_PUT, 6);
    put_edge(&wal, "/projects/a", "/docs/readme", SF_WAL_PUT, 7);
    put_edge(&wal, "/docs/readme", "/docs/guide", SF_WAL_PUT, 8);
    delete_path(&wal, "/docs/guide", 9);
    put_path(&wal, "/docs/readme", "hello2", 10);
    put_tag(&wal, "/docs/readme", "draft", SF_WAL_DELETE, 11);
    put_edge(&wal, "/docs/readme", "/docs/guide", SF_WAL_DELETE, 12);
    delete_path(&wal, "/missing", 13);
    put_path(&wal, "/missing", "back", 14);
    assert(sf_wal_sync(&wal));
    assert(sf_wal_close(&wal));

    assert(sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.last_seq == 14);
    expect_value("/docs/readme", "hello2");
    expect_value("/missing", "back");

    const uint8_t *value = NULL;
    size_t value_len = 0;
    assert(!sf_index_lookup(&index_state, "/docs/guide", &value, &value_len));
    assert(!sf_index_lookup(&index_state, "/nope", &value, &value_len));

    SfIndexEntry entries[8];
    size_t count = 0;
    assert(sf_index_list(&index_state, "/", entries, 8, &count) && count == 4);
    assert(child_is(&entries[0], "docs", SF_INDEX_DIR));
    assert(child_is(&entries[1], "missing", SF_INDEX_FILE));
    assert(child_is(&entries[2], "projects", SF_INDEX_DIR));
    assert(child_is(&entries[3], "readme", SF_INDEX_FILE));
    assert(sf_index_list(&index_state, "/docs", entries, 8, &count) &&
           count == 1 && child_is(&entries[0], "readme", SF_INDEX_FILE));
    assert(sf_index_list(&index_state, "/projects", entries, 8, &count) &&
           count == 1 && child_is(&entries[0], "a", SF_INDEX_FILE));
    assert(sf_index_list(&index_state, "/none", entries, 8, &count) &&
           count == 0);

    SfIndexRef refs[4];
    assert(sf_index_tags(&index_state, "/docs/readme", refs, 4, &count) &&
           count == 1 && key_is(&refs[0], "important"));
    assert(sf_index_tags(&index_state, "/docs/guide", refs, 4, &count) &&
           count == 0);
    assert(sf_index_edges(&index_state, "/projects/a", refs, 4, &count) &&
           count == 1 && key_is(&refs[0], "/docs/readme"));
    assert(sf_index_edges(&index_state, "/docs/readme", refs, 4, &count) &&
           count == 0);
    assert(sf_index_backlinks(&index_state, "/docs/readme", refs, 4, &count) &&
           count == 1 && key_is(&refs[0], "/projects/a"));
    assert(sf_index_backlinks(&index_state, "/docs/guide", refs, 4, &count) &&
           count == 0);

    uint8_t key[SF_WAL_KEY_MAX];
    size_t key_len = path_key(key, "/dup");
    const SfStamp v1 = {0, 15, 15}; // next legacy record after seq 14
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 14, 1, &v1, key, key_len,
                           (const uint8_t *)"x", 1, 0, 0));
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 13, 1, &v1, key, key_len,
                           (const uint8_t *)"x", 1, 0, 0));
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 15, 1, &v1,
                           (const uint8_t *)"?", 1, (const uint8_t *)"x", 1,
                           0, 0));
    size_t bad_len = path_key(key, "/bad/../path");
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 15, 1, &v1, key, bad_len,
                           (const uint8_t *)"x", 1, 0, 0));
    key_len = path_key(key, "/dup");
    assert(sf_index_apply(&index_state, SF_WAL_PUT, 15, 1, &v1, key, key_len,
                          (const uint8_t *)"dup", 3, 0, 0));
    bool dup_dir = false;
    assert(sf_index_exists(&index_state, "/dup", &dup_dir) && !dup_dir);

    assert(sf_wal_close(&wal));
    int raw = open(tmp, O_WRONLY | O_APPEND);
    assert(raw >= 0);
    const uint8_t junk[7] = {'S', 'F', 'W', '1', 1, SF_WAL_PUT, 0};
    assert(write(raw, junk, sizeof junk) == (ssize_t)sizeof junk);
    assert(close(raw) == 0);
    assert(!sf_wal_open(&wal, tmp, false, false));
    assert(sf_wal_open(&wal, tmp, false, true));
    assert(sf_index_load(&index_state, &wal));
    assert(index_state.last_seq == 14);
    expect_value("/docs/readme", "hello2");
    assert(!sf_index_lookup(&index_state, "/dup", &value, &value_len));
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);

    // Over-capacity writes never reach the WAL.
    static uint8_t big[60000];
    memset(big, 'v', sizeof big);
    assert(sf_wal_open(&wal, tmp, true, true));
    uint64_t cap8 = (uint64_t)8 * sizeof(SfIndexSlot) +
                    (uint64_t)16 * sizeof(uint32_t) + 256 +
                    (uint64_t)16 * sizeof(SfHead) +
                    (uint64_t)128 * sizeof(uint64_t);
    sf_index_init_mem(&index_state, cap8);
    assert(sf_index_load(&index_state, &wal));
    for (int i = 0; i < 20; i++) {
        size_t len = i % 2 ? 10 : sizeof big;
        if (i)
            assert(sf_index_truncate(&index_state, &wal, "/grow", 0, NULL));
        assert(sf_index_write(&index_state, &wal, "/grow", 0, big, len, NULL));
        assert(sf_index_write(&index_state, &wal, "/grow", len, "+", 1, NULL));
    }
    char name[32];
    unsigned filled = 0;
    uint64_t before = wal.next_seq;
    for (;; filled++) {
        snprintf(name, sizeof name, "/f%u", filled);
        before = wal.next_seq;
        if (!sf_index_write(&index_state, &wal, name, 0, big, sizeof big,
                            NULL))
            break;
    }
    assert(filled == 7);
    assert(wal.next_seq == before);
    // pwrite: overwrite keeps the tail, writing past the end zero-fills the hole.
    assert(sf_index_truncate(&index_state, &wal, "/grow", 3, NULL));
    assert(sf_index_write(&index_state, &wal, "/grow", 1, "X", 1, NULL));
    expect_value("/grow", "vXv");
    assert(sf_index_write(&index_state, &wal, "/grow", 5, "Y", 1, NULL));
    assert(sf_index_lookup(&index_state, "/grow", &value, &value_len) &&
           value_len == 6 && !memcmp(value, "vXv\0\0Y", 6));
    assert(sf_index_truncate(&index_state, &wal, "/grow", 1, NULL));
    assert(sf_index_write(&index_state, &wal, "/grow", 0, "s", 1, NULL));
    assert(!sf_index_truncate(&index_state, &wal, "/nope", 0, NULL));
    assert(!sf_index_write(&index_state, &wal, "/grow", SF_FILE_MAX, "z", 1,
                           NULL));

    // A second process cannot open a WAL that is already held, and its
    // refused open closes the fd it opened.
#ifdef _WIN32
    char *again[] = {"test_index", "--try-open", tmp, NULL};
    pid_t child = os_spawn(os_self(), again, -1, -1, -1);
    assert(child >= 0);
#else
    fflush(NULL);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        execl(argv[0], argv[0], "--try-open", tmp, (char *)NULL);
        _exit(127);
    }
#endif
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    assert(sf_wal_close(&wal));
    assert(sf_wal_open(&wal, tmp, false, false));
    assert(sf_index_load(&index_state, &wal));
    expect_value("/grow", "s");
    assert(sf_index_lookup(&index_state, "/f0", &value, &value_len) &&
           value_len == sizeof big && value[59999] == 'v');
    assert(sf_wal_close(&wal));
    assert(unlink(tmp) == 0);
    sf_index_init(&index_state);
    test_fs_ops(tmp);
    puts("index tests passed");
    return 0;
}
