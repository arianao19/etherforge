// File model and large-file tests: random writes, truncates and renames
// against a sparse byte-array model, chunk/page edges, holes, huge sparse
// offsets, shrink-then-extend, rename without copying data, and power-loss
// cuts at record boundaries inside a 100 MiB session.
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "index.h"
#include "wal.h"

#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os.h"
#else
#include <unistd.h>
#endif

enum { CHUNK = SF_CHUNK_SIZE, MAX_MODEL_CHUNKS = 64 };

typedef struct {
    uint64_t index;
    uint8_t data[CHUNK];
} MChunk;

typedef struct {
    bool exists;
    uint64_t size;
    MChunk *chunks[MAX_MODEL_CHUNKS];
    unsigned count;
} MFile;

static SfIndex index_state;
static SfWal wal;

static void fresh_file(char *path)
{
    strcpy(path, "/tmp/semfs-file-XXXXXX");
    int fd = mkstemp(path);
    assert(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
}

static MChunk *model_chunk(MFile *f, uint64_t index, bool create)
{
    for (unsigned i = 0; i < f->count; i++)
        if (f->chunks[i]->index == index)
            return f->chunks[i];
    if (!create)
        return NULL;
    assert(f->count < MAX_MODEL_CHUNKS);
    MChunk *c = calloc(1, sizeof *c);
    assert(c);
    c->index = index;
    f->chunks[f->count++] = c;
    return c;
}

static void model_write(MFile *f, uint64_t offset, const void *data, size_t len)
{
    const uint8_t *p = data;
    uint64_t end = offset + len;
    if (end > f->size)
        f->size = end;
    f->exists = true;
    while (len) {
        uint64_t ci = offset / CHUNK;
        size_t in = (size_t)(offset % CHUNK);
        size_t take = CHUNK - in;
        if (take > len)
            take = len;
        MChunk *c = model_chunk(f, ci, true);
        memcpy(c->data + in, p, take);
        offset += take;
        p += take;
        len -= take;
    }
}

static void model_truncate(MFile *f, uint64_t size)
{
    if (!f->exists)
        return;
    if (size < f->size) {
        uint64_t keep_chunks = (size + CHUNK - 1) / CHUNK;
        for (unsigned i = 0; i < f->count;) {
            MChunk *c = f->chunks[i];
            if (c->index >= keep_chunks) {
                free(c);
                f->chunks[i] = f->chunks[--f->count];
                continue;
            }
            if (c->index == keep_chunks - 1 && size % CHUNK) {
                memset(c->data + size % CHUNK, 0, CHUNK - size % CHUNK);
            }
            i++;
        }
    }
    f->size = size;
}

static void model_read(const MFile *f, uint64_t offset, uint8_t *out,
                       size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint64_t at = offset + i;
        if (at >= f->size) {
            out[i] = 0;
            continue;
        }
        uint64_t ci = at / CHUNK;
        MChunk *c = model_chunk((MFile *)f, ci, false);
        out[i] = c ? c->data[at % CHUNK] : 0;
    }
}

static void check_file(const char *path, const MFile *f)
{
    bool is_dir = false;
    assert(sf_index_exists(&index_state, path, &is_dir) == f->exists);
    if (!f->exists) {
        assert(!is_dir);
        return;
    }
    assert(!is_dir);
    uint64_t size = 0;
    assert(sf_index_size(&index_state, path, &size) && size == f->size);
    uint64_t count = 0;
    if (f->size <= 300000) {
        count = (f->size + 3456) / 3457;
    } else {
        count = f->count * 5 + 8;
    }
    for (uint64_t k = 0; k < count; k++) {
        uint64_t at;
        if (f->size <= 300000) {
            at = k * 3457;
        } else {
            unsigned c = (unsigned)(k / 5);
            unsigned sub = (unsigned)(k % 5);
            if (c < f->count) {
                uint64_t start = f->chunks[c]->index * CHUNK;
                at = start + (sub == 0 ? 0 : sub == 4 ? CHUNK - 32
                                                     : sub * 4096);
                if (at > f->size)
                    at = f->size;
            } else {
                at = (unsigned)(k % 7) * (f->size / 8);
            }
        }
        uint8_t got[4096], want[4096];
        size_t len = 4096;
        if (at + len > f->size)
            len = (size_t)(f->size - at);
        if (!len)
            continue;
        size_t ngot = 0;
        assert(sf_index_read(&index_state, path, at, got, len, &ngot) ==
                   SF_INDEX_READ_OK &&
               ngot == len);
        model_read(f, at, want, len);
        assert(!memcmp(got, want, len));
    }
    if (f->size) {
        uint8_t got[16], want[16];
        size_t ngot = 0;
        uint64_t tail = f->size > 16 ? f->size - 16 : 0;
        size_t len = (size_t)(f->size - tail);
        assert(sf_index_read(&index_state, path, tail, got, len, &ngot) ==
                   SF_INDEX_READ_OK &&
               ngot == len);
        model_read(f, tail, want, len);
        assert(!memcmp(got, want, len));
    }
}

static void test_model(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    MFile m[2];
    memset(m, 0, sizeof m);
    const char *paths[2] = {"/m0", "/m1"};
    uint32_t rng = 1234567;
    for (unsigned step = 0; step < 120; step++) {
        rng = rng * 1664525u + 1013904223u;
        unsigned which = (rng >> 8) % 2;
        rng = rng * 1664525u + 1013904223u;
        uint64_t limit = 220000;
        uint64_t offset = (rng >> 4) % (limit - 1);
        rng = rng * 1664525u + 1013904223u;
        /* Hit chunk edges often. */
        if (step % 7 == 0)
            offset = offset >= CHUNK ? (offset / CHUNK) * CHUNK - 3 : 0;
        if (step % 11 == 0)
            offset = (uint64_t)(step % 5) * 65536;
        if (offset >= limit)
            offset = limit - 1;
        rng = rng * 1664525u + 1013904223u;
        size_t len = 1 + ((rng >> 4) % 4000);
        if (offset + len > limit)
            len = (size_t)(limit - offset);
        if (step % 17 == 13) {
            uint64_t new_size = (rng >> 8) % 200000;
            assert(sf_index_truncate(&index_state, &wal, paths[which],
                                     new_size, NULL));
            model_truncate(&m[which], new_size);
        } else {
            uint8_t buf[4096];
            for (size_t i = 0; i < len; i++)
                buf[i] = (uint8_t)(step * 31 + i * 7);
            assert(sf_index_write(&index_state, &wal, paths[which], offset,
                                  buf, len, NULL));
            model_write(&m[which], offset, buf, len);
        }
        check_file(paths[which], &m[which]);
    }
    // Explicit shrink-then-extend: discarded bytes must not come back.
    MFile shrink_model;
    memset(&shrink_model, 0, sizeof shrink_model);
    MFile *sh = &shrink_model;
    uint8_t pattern[160 * 1024];
    for (size_t i = 0; i < sizeof pattern; i++)
        pattern[i] = (uint8_t)(i * 13 + 5);
    assert(sf_index_write(&index_state, &wal, "/shrink", 0, pattern,
                          sizeof pattern, NULL));
    model_write(sh, 0, pattern, sizeof pattern); // reused below for /shrink
    assert(sf_index_truncate(&index_state, &wal, "/shrink", 96 * 1024,
                             NULL));
    assert(sf_index_truncate(&index_state, &wal, "/shrink", 256 * 1024,
                             NULL));
    model_truncate(sh, 96 * 1024);
    model_truncate(sh, 256 * 1024);
    (void)sh;
    // Model above holds /m0, so check /shrink separately against a fresh
    // expected byte array.
    uint8_t got[256 * 1024];
    size_t n = 0;
    assert(sf_index_read(&index_state, "/shrink", 0, got, sizeof got, &n) ==
               SF_INDEX_READ_OK &&
           n == sizeof got);
    assert(!memcmp(got, pattern, 96 * 1024));
    for (size_t i = 96 * 1024; i < sizeof got; i++)
        assert(got[i] == 0);

    // Sparse writes at 2^32 and 2^40, holes, truncate across depths.
    MFile *big = &m[1];
    uint8_t x = 'X';
    uint64_t off32 = (UINT64_C(1) << 32) + 5;
    uint64_t off40 = (UINT64_C(1) << 40) + 7;
    assert(sf_index_write(&index_state, &wal, paths[1], off32, &x, 1, NULL));
    model_write(big, off32, &x, 1);
    assert(sf_index_write(&index_state, &wal, paths[1], off40, "abc", 3,
                          NULL));
    model_write(big, off40, "abc", 3);
    uint64_t trunc = off40 + 2;
    assert(sf_index_truncate(&index_state, &wal, paths[1], trunc, NULL));
    model_truncate(big, trunc);
    check_file(paths[1], big);
    // Extend past the old tail: old 'c' at off40+2 stays discarded.
    uint64_t ext = off40 + 100000;
    assert(sf_index_truncate(&index_state, &wal, paths[1], ext, NULL));
    model_truncate(big, ext);
    check_file(paths[1], big);
    // Shrink all the way to inline and extend again.
    uint8_t keep = 'k';
    assert(sf_index_write(&index_state, &wal, paths[1], 10, &keep, 1, NULL));
    model_write(big, 10, &keep, 1);
    assert(sf_index_truncate(&index_state, &wal, paths[1], 20000, NULL));
    model_truncate(big, 20000);
    assert(sf_index_truncate(&index_state, &wal, paths[1], 200000, NULL));
    model_truncate(big, 200000);
    check_file(paths[1], big);
    uint8_t zero[64];
    memset(zero, 0, sizeof zero);
    assert(sf_index_read(&index_state, paths[1], 20000, got, sizeof zero,
                         &n) == SF_INDEX_READ_OK);
    assert(!memcmp(got, zero, sizeof zero));

    // Rename a 1 MiB file: the log grows by the tree ids, never the bytes.
    uint8_t *meg = malloc(1 << 20);
    assert(meg);
    for (size_t i = 0; i < (1u << 20); i++)
        meg[i] = (uint8_t)(i * 29 + 3);
    assert(sf_index_write(&index_state, &wal, "/meg", 0, meg, 1 << 20, NULL));
    off_t before = lseek(wal.fd, 0, SEEK_END);
    assert(sf_index_rename(&index_state, &wal, "/meg", "/meg2", NULL, NULL));
    off_t after = lseek(wal.fd, 0, SEEK_END);
    assert(after - before < 20000);
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, "/meg", &is_dir));
    uint8_t *back = malloc(1 << 20);
    assert(back);
    assert(sf_index_read(&index_state, "/meg2", 0, back, 1 << 20, &n) ==
               SF_INDEX_READ_OK &&
           n == (1u << 20) && !memcmp(back, meg, 1 << 20));
    free(back);
    free(meg);
    for (unsigned i = 0; i < 2; i++)
        while (m[i].count)
            free(m[i].chunks[--m[i].count]);
    while (shrink_model.count)
        free(shrink_model.chunks[--shrink_model.count]);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static uint8_t pattern_byte(uint64_t pos)
{
    return (uint8_t)((pos / CHUNK) * 17 + (pos % CHUNK) * 3);
}

static void fill_pattern(uint8_t *buf, uint64_t at)
{
    for (size_t i = 0; i < CHUNK; i++)
        buf[i] = pattern_byte(at + i);
}

static void test_large_powerloss(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/big", 0, "OLD", 3, NULL));
    const uint64_t total = UINT64_C(100) * 1024 * 1024;
    static uint8_t buf[CHUNK];
    for (uint64_t at = 0; at < total; at += CHUNK) {
        fill_pattern(buf, at);
        assert(sf_index_stage_write(&index_state, &wal, "/big", at, buf,
                                    CHUNK));
    }
    assert(sf_index_session_commit(&index_state, &wal, "/big"));
    uint64_t next = wal.next_seq;
    uint64_t *offs = calloc((size_t)next + 1, sizeof *offs);
    assert(offs);
    offs[0] = 0;
    static uint8_t rec[SF_WAL_RECORD_MAX];
    for (uint64_t seq = 1; seq < next; seq++) {
        size_t len = 0;
        assert(sf_wal_read(&wal, seq, rec, sizeof rec, &len));
        uint32_t kl = (uint32_t)rec[16] << 24 | (uint32_t)rec[17] << 16 |
                      (uint32_t)rec[18] << 8 | rec[19];
        uint32_t vl = (uint32_t)rec[20] << 24 | (uint32_t)rec[21] << 16 |
                      (uint32_t)rec[22] << 8 | rec[23];
        assert(len == SF_WAL_HEADER_V2 + kl + vl);
        offs[seq] = offs[seq - 1] + len;
    }
    assert(sf_wal_close(&wal));
    uint64_t full = offs[next - 1];
    assert(full > total);
    // Full log: new content and size.
    assert(sf_wal_open(&wal, tmp, false, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/big", &size) && size == total);
    uint8_t check[64];
    size_t got = 0;
    uint64_t probe[] = {0, CHUNK - 7, 64 * 1024 * 1024 - 32, total - 64};
    for (unsigned p = 0; p < sizeof probe / sizeof probe[0]; p++) {
        fill_pattern(buf, probe[p]);
        assert(sf_index_read(&index_state, "/big", probe[p], check,
                             sizeof check, &got) == SF_INDEX_READ_OK &&
               got == sizeof check &&
               !memcmp(check, buf, sizeof check));
    }
    assert(sf_wal_close(&wal));
    // Cut at selected record boundaries from the end down, plus one byte
    // before the end of the commit record (torn tail). Before the commit the
    // old version stays visible through every prefix of staged chunks/pages.
    uint64_t cuts[16];
    unsigned ncuts = 0;
    cuts[ncuts++] = full - 1;           // inside the commit record
    cuts[ncuts++] = offs[next - 2];      // just before commit
    cuts[ncuts++] = offs[next - 2] - 1;  // inside a page or chunk before it
    for (unsigned k = 1; k <= 8; k++) {
        uint64_t seq = (next - 1) * k / 9;
        cuts[ncuts++] = offs[seq];
    }
    cuts[ncuts++] = offs[1600]; // before the first page record
    (void)ncuts;
    for (unsigned i = 1; i < ncuts; i++) {
        uint64_t v = cuts[i];
        unsigned j = i;
        while (j && cuts[j - 1] < v) {
            cuts[j] = cuts[j - 1];
            j--;
        }
        cuts[j] = v;
    }
    for (unsigned c = 0; c < ncuts; c++) {
        uint64_t cut = cuts[c];
        int fd = open(tmp, O_WRONLY);
        assert(fd >= 0 && ftruncate(fd, (off_t)cut) == 0 && close(fd) == 0);
        assert(sf_wal_open(&wal, tmp, false, true));
        assert(sf_index_load(&index_state, &wal));
        uint64_t sz = 0;
        assert(sf_index_size(&index_state, "/big", &sz) && sz == 3);
        const uint8_t *v = NULL;
        size_t vl = 0;
        assert(sf_index_lookup(&index_state, "/big", &v, &vl) && vl == 3 &&
               !memcmp(v, "OLD", 3));
        assert(sf_wal_close(&wal));
    }
    free(offs);
    assert(unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static uint8_t read_at(const char *path, uint64_t offset)
{
    uint8_t byte = 0;
    size_t got = 0;
    assert(sf_index_read(&index_state, path, offset, &byte, 1, &got) ==
               SF_INDEX_READ_OK &&
           got == 1);
    return byte;
}

typedef struct {
    unsigned count;
} ConflictCount;

static void count_conflict(void *ctx, const char *derived, const char *path,
                           bool hidden, uint32_t origin, uint64_t oseq,
                           uint64_t mtime)
{
    (void)derived, (void)path, (void)hidden, (void)origin, (void)oseq,
        (void)mtime;
    ((ConflictCount *)ctx)->count++;
}

static unsigned conflict_count(void)
{
    ConflictCount c = {0};
    assert(sf_index_conflicts(&index_state, count_conflict, &c));
    return c.count;
}

static void test_session_shrink_pages(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t pos = UINT64_C(70) * 1024 * 1024;
    assert(sf_index_write(&index_state, &wal, "/deep", pos, "A", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/deep", pos, "B", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/deep", pos + CHUNK, "C",
                                1));
    assert(sf_index_stage_truncate(&index_state, &wal, "/deep",
                                   UINT64_C(32) * 1024 * 1024));
    assert(sf_index_stage_truncate(&index_state, &wal, "/deep",
                                   pos + CHUNK + 100));
    assert(read_at("/deep", pos) == 0);
    assert(read_at("/deep", pos + CHUNK) == 0);
    assert(sf_index_session_commit(&index_state, &wal, "/deep"));
    assert(read_at("/deep", pos) == 0);
    assert(read_at("/deep", pos + CHUNK) == 0);
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/deep", &size) &&
           size == pos + CHUNK + 100);
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    assert(read_at("/deep", pos) == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_lower_depth_retry(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t high = (UINT64_C(1) << 36) + 1;
    uint64_t a = 16 * (uint64_t)CHUNK;
    uint64_t b = (1024 + 16) * (uint64_t)CHUNK;
    assert(sf_index_stage_write(&index_state, &wal, "/d3", high - 1, "z", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/d3", a, "a", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/d3", a + CHUNK, "b",
                                1));
    assert(sf_index_stage_write(&index_state, &wal, "/d3", b, "c", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/d3", b + CHUNK, "d",
                                1));
    assert(sf_index_stage_truncate(&index_state, &wal, "/d3",
                                   UINT64_C(2) * 1024 * 1024 * 1024));
    wal.fail_append = 1;
    assert(!sf_index_session_commit(&index_state, &wal, "/d3"));
    wal.fail_append = -1;
    assert(sf_index_session_commit(&index_state, &wal, "/d3"));
    assert(read_at("/d3", a) == 'a');
    assert(read_at("/d3", a + CHUNK) == 'b');
    assert(read_at("/d3", b) == 'c');
    assert(read_at("/d3", b + CHUNK) == 'd');
    assert(sf_wal_close(&wal) && sf_wal_open(&wal, tmp, false, false) &&
           sf_index_load(&index_state, &wal));
    assert(read_at("/d3", a) == 'a');
    assert(read_at("/d3", b) == 'c');
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_commit_retry_after_page_link(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t base = 1100 * (uint64_t)CHUNK;
    assert(sf_index_write(&index_state, &wal, "/d2", base, "A", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/d2", base, "B", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/d2", base + CHUNK, "C",
                                1));
    assert(sf_index_stage_truncate(&index_state, &wal, "/d2", base + CHUNK));
    wal.fail_append = 1;
    assert(!sf_index_session_commit(&index_state, &wal, "/d2"));
    wal.fail_append = -1;
    assert(sf_index_stage_write(&index_state, &wal, "/d2", base, "Z", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/d2", base + CHUNK, "D",
                                1));
    assert(sf_index_session_commit(&index_state, &wal, "/d2"));
    assert(read_at("/d2", base) == 'Z');
    assert(read_at("/d2", base + CHUNK) == 'D');

    // Depth 3: a failed parent-page allocation must not leave the child page
    // marked appended.
    uint64_t high = (UINT64_C(1) << 36) + 4096;
    assert(sf_index_write(&index_state, &wal, "/d3b", high, "P", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/d3b", 0, "Q", 1));
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_session_commit(&index_state, &wal, "/d3b"));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_session_commit(&index_state, &wal, "/d3b"));
    assert(read_at("/d3b", 0) == 'Q');
    assert(read_at("/d3b", high) == 'P');
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_pending_sync(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    assert(sf_index_write(&index_state, &wal, "/s", 0, "old", 3, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/s", 0, "new", 3));
    wal.fail_sync = 0;
    assert(!sf_index_session_commit(&index_state, &wal, "/s"));
    assert(sf_index_session_dirty(&index_state, "/s"));
    uint64_t tip = wal.next_seq;
    wal.fail_sync = -1;
    assert(sf_index_session_commit(&index_state, &wal, "/s"));
    assert(wal.next_seq == tip);
    assert(read_at("/s", 1) == 'e');
    assert(conflict_count() == 0);

    // A staging write after a failed sync first finishes that sync and starts
    // from the applied head.
    assert(sf_index_stage_write(&index_state, &wal, "/s2", 0, "abc", 3));
    assert(sf_index_stage_write(&index_state, &wal, "/s2", 3, "d", 1));
    wal.fail_sync = 0;
    assert(!sf_index_session_commit(&index_state, &wal, "/s2"));
    wal.fail_sync = -1;
    assert(sf_index_stage_write(&index_state, &wal, "/s2", 4, "e", 1));
    assert(sf_index_session_commit(&index_state, &wal, "/s2"));
    assert(read_at("/s2", 4) == 'e');
    assert(conflict_count() == 0);

    // Large commit: same retry syncs only, no second head.
    static uint8_t data[100 * 1024];
    memset(data, 'L', sizeof data);
    assert(sf_index_stage_write(&index_state, &wal, "/big", 0, data,
                                sizeof data));
    wal.fail_sync = 0;
    assert(!sf_index_session_commit(&index_state, &wal, "/big"));
    tip = wal.next_seq;
    wal.fail_sync = -1;
    assert(sf_index_session_commit(&index_state, &wal, "/big"));
    assert(wal.next_seq == tip);
    assert(read_at("/big", sizeof data - 1) == 'L');
    assert(conflict_count() == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_staging_rollback(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    uint64_t base = 1100 * (uint64_t)CHUNK;
    assert(sf_index_write(&index_state, &wal, "/rb", base, "A", 1, NULL));
    assert(sf_index_stage_write(&index_state, &wal, "/rb", base, "B", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/rb", base + CHUNK, "C",
                                1));
    uint64_t before_size = 0;
    assert(sf_index_size(&index_state, "/rb", &before_size));
    // Shrink needs a new dirty page; the failed call keeps size and bytes.
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_stage_truncate(&index_state, &wal, "/rb",
                                    UINT64_C(20) * 1024 * 1024));
    sf_index_set_alloc_fail(&index_state, -1);
    uint64_t size = 0;
    assert(sf_index_size(&index_state, "/rb", &size) && size == before_size);
    assert(read_at("/rb", base) == 'B');
    assert(read_at("/rb", base + CHUNK) == 'C');
    // A failed write spanning chunks keeps the old bytes and size.
    const uint64_t rw_size = SF_INLINE_MAX + (uint64_t)CHUNK;
    assert(sf_index_write(&index_state, &wal, "/rw", 0, "hello", 5, NULL));
    assert(sf_index_stage_truncate(&index_state, &wal, "/rw", rw_size));
    assert(sf_index_session_commit(&index_state, &wal, "/rw"));
    assert(sf_index_stage_write(&index_state, &wal, "/rw", 10, "1", 1));
    assert(sf_index_stage_write(&index_state, &wal, "/rw", rw_size - 111, "2", 1));
    assert(sf_index_session_commit(&index_state, &wal, "/rw"));
    assert(read_at("/rw", 10) == '1');
    uint8_t old_tail = read_at("/rw", rw_size - 111);
    size = 0;
    assert(sf_index_size(&index_state, "/rw", &size));
    before_size = size;
    wal.fail_append = 0;
    assert(!sf_index_stage_write(&index_state, &wal, "/rw", CHUNK - 2, "xyz",
                                 3));
    wal.fail_append = 0;
    assert(!sf_index_stage_write(&index_state, &wal, "/rw", 2 * (uint64_t)CHUNK - 2,
                                 "uvw", 3));
    wal.fail_append = -1;
    assert(sf_index_size(&index_state, "/rw", &size) && size == before_size);
    assert(read_at("/rw", CHUNK - 2) == 0);
    assert(read_at("/rw", rw_size - 111) == old_tail);
    // Failed grow on an extend keeps the old size.
    sf_index_set_alloc_fail(&index_state, 0);
    assert(!sf_index_stage_truncate(&index_state, &wal, "/rw",
                                    UINT64_C(1) << 40));
    sf_index_set_alloc_fail(&index_state, -1);
    assert(sf_index_size(&index_state, "/rw", &size) && size == before_size);
    assert(sf_index_session_commit(&index_state, &wal, "/rw"));
    // A failed commit on a fresh large session frees its pages too.
    static uint8_t big[CHUNK + 1];
    memset(big, 'x', sizeof big);
    uint64_t bigpos = UINT64_C(70) * 1024 * 1024;
    wal.fail_append = 1;
    assert(!sf_index_write(&index_state, &wal, "/newbig", bigpos, big,
                           sizeof big, NULL));
    wal.fail_append = -1;
    bool is_dir = false;
    assert(!sf_index_exists(&index_state, "/newbig", &is_dir));
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

static void test_sequential_write_amplification(void)
{
    char tmp[32];
    fresh_file(tmp);
    sf_index_init(&index_state);
    assert(sf_wal_open(&wal, tmp, true, true) &&
           sf_index_load(&index_state, &wal));
    static uint8_t data[4096];
    uint64_t before = wal.valid_end;
    for (unsigned i = 0; i < 16; i++) {
        memset(data, (int)('a' + i), sizeof data);
        assert(sf_index_stage_write(&index_state, &wal, "/seq",
                                    (uint64_t)i * sizeof data, data,
                                    sizeof data));
    }
    assert(sf_index_session_commit(&index_state, &wal, "/seq"));
    uint64_t bytes = wal.valid_end - before;
    assert(bytes <= SF_CHUNK_SIZE + 1024);
    for (unsigned i = 0; i < 16; i++)
        assert(read_at("/seq", (uint64_t)i * sizeof data) ==
               (uint8_t)('a' + i));
    assert(read_at("/seq", 16 * (uint64_t)sizeof data - 1) ==
           (uint8_t)('a' + 15));
    // A zero-length write past EOF succeeds without opening a session.
    assert(sf_index_write(&index_state, &wal, "/z", 0, "abc", 3, NULL));
    uint64_t size = 0;
    assert(sf_index_stage_write(&index_state, &wal, "/z", 1000000, NULL, 0));
    assert(sf_index_size(&index_state, "/z", &size) && size == 3);
    assert(sf_index_session_count(&index_state) == 0);
    assert(sf_wal_close(&wal) && unlink(tmp) == 0);
    sf_index_init(&index_state);
}

int main(void)
{
    test_model();
    test_large_powerloss();
    test_session_shrink_pages();
    test_lower_depth_retry();
    test_commit_retry_after_page_link();
    test_pending_sync();
    test_staging_rollback();
    test_sequential_write_amplification();
    puts("file tests passed");
    return 0;
}
