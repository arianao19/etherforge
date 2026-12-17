#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 // glibc < 2.12 shows pread/mkstemp only with XSI
#include "index.h"

#undef NDEBUG // checks have side effects: never compile them out
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static SfIndex index_state;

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
    // Create/remove churn past the slot limit reuses dead slots.
    char name[32];
    for (unsigned i = 0; i < SF_INDEX_MAX_ENTRIES + 10; i++) {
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

int main(void)
{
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
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 14, &v1, key, key_len,
                           (const uint8_t *)"x", 1));
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 13, &v1, key, key_len,
                           (const uint8_t *)"x", 1));
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 15, &v1,
                           (const uint8_t *)"?", 1,
                           (const uint8_t *)"x", 1));
    size_t bad_len = path_key(key, "/bad/../path");
    assert(!sf_index_apply(&index_state, SF_WAL_PUT, 15, &v1, key, bad_len,
                           (const uint8_t *)"x", 1));
    key_len = path_key(key, "/dup");
    assert(sf_index_apply(&index_state, SF_WAL_PUT, 15, &v1, key, key_len,
                          (const uint8_t *)"dup", 3));
    expect_value("/dup", "dup");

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

    // Repeated rewrites reuse arena space; over-capacity writes never reach the WAL.
    static uint8_t big[60000];
    memset(big, 'v', sizeof big);
    assert(sf_wal_open(&wal, tmp, true, true));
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
    assert(filled == (SF_INDEX_VALUE_BYTES - 11) / sizeof big);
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
    assert(!sf_index_write(&index_state, &wal, "/grow", SF_WAL_VALUE_MAX, "z",
                           1, NULL));

    // A second process cannot open a WAL that is already held.
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        SfWal other;
        _exit(sf_wal_open(&other, tmp, false, false) ? 1 : 0);
    }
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
    test_fs_ops(tmp);
    puts("index tests passed");
    return 0;
}
